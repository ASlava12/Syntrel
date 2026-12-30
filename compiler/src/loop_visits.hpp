#pragma once
#include "lang/mir.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace lang::detail {
// Upper bounds per function invocation, including the final guard test.
// Analyze only single-entry cyclic components. An inner loop can restart
// on every outer iteration, so a local trip count is not a visit bound.
inline std::unordered_map<BlockId,std::uint64_t> loop_visits(const Function& f) {
    using U=std::uint64_t;
    struct Input { BlockId from; Reg value; };
    std::unordered_map<Reg,std::vector<Input>> inputs;
    std::unordered_map<Reg,const Instruction*> defs;
    std::vector<std::vector<BlockId>> predecessors(f.blocks.size());
    std::vector<BlockId> order;
    std::vector<bool> seen(f.blocks.size());
    std::vector<std::pair<BlockId,std::size_t>> stack{{0,0}};
    seen[0]=true;
    while (!stack.empty()) {
        auto& [id,next]=stack.back();
        const auto& b=f.blocks[id];
        if (next==b.exit.edges.size()) {
            for (const auto& inst:b.instructions) defs.emplace(inst.result.id,&inst);
            order.push_back(id);
            stack.pop_back();
            continue;
        }
        const auto& e=b.exit.edges[next++];
        predecessors[e.target].push_back(id);
        const auto& params=f.blocks[e.target].parameters;
        for (std::size_t i=0;i<params.size();++i)
            inputs[params[i].id].push_back({id,e.arguments[i]});
        if (!seen[e.target]) {
            seen[e.target]=true;
            stack.emplace_back(e.target,0);
        }
    }

    auto bits=[](const Value& v)->std::optional<U> {
        if (!v.type.is_integer() || v.bits.getBitWidth()>64) return {};
        if (v.type.is_big_integer()) return static_cast<U>(v.bits.getSExtValue());
        return v.bits.getZExtValue();
    };
    auto literal=[&](Reg r)->std::optional<U> {
        auto it=defs.find(r);
        if (it==defs.end()) return {};
        const auto& inst=*it->second;
        if (inst.op==Op::Constant) return bits(*inst.literal);
        if (inst.op==Op::Neg && inst.result.type.is_big_integer()) {
            auto arg=defs.find(inst.operands[0]);
            if (arg!=defs.end() && arg->second->op==Op::Constant) {
                auto value=bits(*arg->second->literal);
                if (value && *value!=(U{1}<<63)) return U{0}-*value;
            }
        }
        return {};
    };
    std::unordered_map<BlockId,U> result;
    std::vector<std::optional<BlockId>> owner(f.blocks.size());
    while (!order.empty()) {
        const auto h=order.back();
        order.pop_back();
        if (owner[h]) continue;
        std::vector<BlockId> component{h};
        owner[h]=h;
        bool single=true;
        for (std::size_t i=0;i<component.size();++i) {
            for (auto pred:predecessors[component[i]]) {
                if (!owner[pred]) {
                    owner[pred]=h;
                    component.push_back(pred);
                } else if (owner[pred]!=h && i!=0) single=false;
            }
        }
        const auto& header=f.blocks[h];
        const auto& exit=header.exit;
        if (!single || exit.kind!=ExitKind::Branch || owner[exit.edges[0].target]!=h ||
            owner[exit.edges[1].target]==h || !defs.contains(*exit.value)) continue;
        const auto& test=*defs.at(*exit.value);
        if (!is_ordering(test.op)) continue;
        // Arbitrary Int can encode a right literal directly in the MIR.
        const bool reversed=!test.literal && literal(test.operands[0]).has_value();
        const auto counter=test.operands[reversed?1:0];
        const auto limit=test.literal?bits(*test.literal):literal(test.operands[reversed?0:1]);
        if (!limit) continue;
        auto param=std::find_if(header.parameters.begin(),header.parameters.end(),
                               [&](const Binding& p){return p.id==counter;});
        if (param==header.parameters.end() || param->type.overflow!=OverflowPolicy::Checked) continue;
        const bool up=(test.op==Op::Less || test.op==Op::LessEqual)!=reversed;
        const bool inclusive=test.op==Op::LessEqual || test.op==Op::GreaterEqual;
        // Flip the sign bit to map signed comparisons to unsigned distances.
        const auto width=param->type.is_big_integer()?64:param->type.bits;
        const U sign=param->type.is_signed()?U{1}<<(width-1):0;
        std::optional<U> start,step;
        bool valid=true;
        std::vector<std::pair<Reg,bool>> pending;
        for (auto [from,r]:inputs.at(counter)) {
            if (owner[from]==h) pending.emplace_back(r,false);
            else if (auto c=literal(r);c && !start) start=*c^sign;
            else valid=false;
        }
        if (!valid || !start) continue;
        // Trace every forwarded block argument, including parallel edges
        // and cycles that carry the outer counter through a nested loop.
        // Each path must lead to this header parameter through one update.
        std::unordered_set<Reg> visited[2];
        bool reached=false;
        while (valid && !pending.empty()) {
            const auto [r,updated]=pending.back();
            pending.pop_back();
            if (!visited[updated].insert(r).second) continue;
            if (r==counter) {
                reached=true;
                valid=updated;
            } else if (auto args=inputs.find(r);args!=inputs.end()) {
                for (auto [from,value]:args->second) {
                    if (owner[from]!=h) valid=false;
                    pending.emplace_back(value,updated);
                }
            } else if (auto it=defs.find(r);!updated && it!=defs.end() &&
                       it->second->op==(up?Op::Add:Op::Sub)) {
                const auto& inst=*it->second;
                const auto& args=inst.operands;
                const auto side=!inst.literal && up && literal(args[0])?0:1;
                const auto delta=inst.literal?bits(*inst.literal):literal(args[side]);
                if (!delta || !*delta || (*delta&sign)) valid=false;
                else {
                    step=std::min(step.value_or(*delta),*delta);
                    pending.emplace_back(args[1-side],true);
                }
            } else valid=false;
        }
        if (!valid || !reached || !step) continue;
        const U stop=*limit^sign;
        const U lo=up?*start:stop,hi=up?stop:*start;
        if (lo>hi || (lo==hi && !inclusive)) result[h]=1;
        else {
            // One initial visit and at most one return per in-range value.
            const U extra=(hi-lo-(inclusive?0:1)) / *step;
            if (extra<=UINT64_MAX-2) result[h]=extra+2;
        }
    }
    return result;
}
} // namespace lang::detail
