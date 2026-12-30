#pragma once
#include "array_bounds.hpp"
#include "lang/numeric.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace lang::detail {
struct LoopVisits {
    std::unordered_map<BlockId,std::uint64_t> total,per_entry;
};
// Upper bounds including the final guard test.
// Analyze only single-entry cyclic components. An inner loop can restart
// on every outer iteration, so a local trip count is not a visit bound.
inline LoopVisits loop_visits(const Function& f) {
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
    struct Loop {
        Reg counter;
        U start,step,last; // last is an inclusive bound in the direction of travel
        U trips;           // body executions per loop entry
        U starts,bodies;   // loop entries and body executions per function call
        bool up,uniform,arithmetic;
    };
    // A block argument may carry the outer counter through a diamond or
    // around the inner loop. Stop at the enclosing header, never follow
    // a different parameter back to a previous outer iteration.
    std::unordered_map<BlockId,Loop> loops;
    std::vector<std::optional<BlockId>> parent(f.blocks.size());
    std::vector<std::size_t> rank(f.blocks.size());
    for (std::size_t i=0;i<order.size();++i) rank[order[i]]=i;
    auto forwarded=[&](Reg value,BlockId outer) {
        const auto origin=loops.at(outer).counter;
        std::unordered_set<Reg> visited,barrier;
        for (const auto& p:f.blocks[outer].parameters) barrier.insert(p.id);
        std::vector<Reg> work{value};
        bool found=false;
        while (!work.empty()) {
            const auto r=work.back();
            work.pop_back();
            if (r==origin) {found=true;continue;}
            if (!visited.insert(r).second) continue;
            auto it=inputs.find(r);
            if (it==inputs.end() || barrier.contains(r)) return false;
            for (auto arg:it->second) work.push_back(arg.value);
        }
        return found;
    };
    // Follow unsigned mask sources through forwarding, clearing and OR.
    // These operations cannot introduce a bit above every seed. Treat any
    // unrecognized producer as full width, including a dynamic new bit.
    std::optional<std::unordered_map<Reg,U>> bounds;
    auto mask_width=[&](Reg value,unsigned width)->U {
        // A right shift of the initial value can further reduce its width.
        unsigned cap=width;
        if (auto it=defs.find(value);it!=defs.end() && it->second->op==Op::Shr) {
            const auto& shift=*it->second;
            auto count=defs.find(shift.operands[1]);
            if (count!=defs.end() && count->second->op==Op::Constant)
                if (auto b=numeric::shift_bound(shift.result.type,*count->second->literal)) cap=b->bits;
        }
        std::unordered_set<Reg> visited;
        std::vector<Reg> work{value};
        unsigned high=0;
        while (!work.empty()) {
            const auto r=work.back();
            work.pop_back();
            if (!visited.insert(r).second) continue;
            if (auto it=inputs.find(r);it!=inputs.end()) {
                for (auto arg:it->second) work.push_back(arg.value);
                continue;
            }
            if (!defs.contains(r)) return cap;
            const auto& inst=*defs.at(r);
            const auto& args=inst.operands;
            if (inst.op==Op::Constant) high=std::max(high,inst.literal->bits.getActiveBits());
            else if (inst.op==Op::BitOr) {
                work.push_back(args[0]);
                work.push_back(args[1]);
            } else if (inst.op==Op::BitAnd || inst.op==Op::Shr) {
                // A constant AND mask also limits an unknown input.
                work.push_back(inst.op==Op::BitAnd && literal(args[1])?args[1]:args[0]);
            } else if (inst.op==Op::Shl && defs.contains(args[0]) &&
                       defs.at(args[0])->op==Op::Constant) {
                const unsigned base=defs.at(args[0])->literal->bits.getActiveBits();
                auto shift=literal(args[1]);
                if (!shift && defs.contains(args[1])) {
                    const auto& index=*defs.at(args[1]);
                    if (index.op==Op::Shr && array_bounds::u64(index.result.type)) {
                        const auto by=literal(index.operands[1]);
                        if (!bounds) proven_array_indices(f,&bounds.emplace());
                        auto hi=bounds->find(index.operands[0]);
                        if (hi!=bounds->end() && by && *by<64) shift=hi->second>>*by;
                    }
                }
                if (!shift || *shift>=width-base) return cap;
                high=std::max(high,base+static_cast<unsigned>(*shift));
            } else return cap;
        }
        return std::min(cap,high);
    };
    LoopVisits result;
    std::vector<std::optional<BlockId>> owner(f.blocks.size());
    using Origins=std::unordered_map<Reg,Reg>;
    auto analyze=[&](BlockId h,const Loop* outer,const Instruction& test,
                     const Origins& origins,bool shifting)->std::optional<Loop> {
        const auto& header=f.blocks[h];
        bool reversed=false;
        std::optional<U> limit;
        if (shifting) {
            // Only unsigned comparisons equivalent to a nonzero test.
            if (test.literal || (test.op!=Op::NotEqual && test.op!=Op::Greater && test.op!=Op::Less))
                return {};
            auto zero=[&](Reg r) {
                auto it=defs.find(r);
                return it!=defs.end() && it->second->op==Op::Constant &&
                       it->second->result.type.kind==TypeKind::Unsigned && it->second->literal->bits.isZero();
            };
            reversed=zero(test.operands[0]);
            if ((!reversed && !zero(test.operands[1])) ||
                (test.op!=Op::NotEqual && (test.op==Op::Less)!=reversed)) return {};
            limit=0;
        } else {
            if (!is_ordering(test.op)) return {};
            // Arbitrary Int can encode a right literal directly in the MIR.
            reversed=!test.literal && literal(test.operands[0]).has_value();
            limit=test.literal?bits(*test.literal):literal(test.operands[reversed?0:1]);
            if (!limit) {
                if (!outer || !outer->arithmetic || test.literal) return {};
                reversed=forwarded(test.operands[0],*parent[h]);
                if (!reversed && !forwarded(test.operands[1],*parent[h])) return {};
            }
        }
        const bool dependent=!limit;
        auto counter=test.operands[reversed?1:0];
        if (auto it=origins.find(counter);it!=origins.end()) counter=it->second;
        auto param=std::find_if(header.parameters.begin(),header.parameters.end(),
                               [&](const Binding& p){return p.id==counter;});
        if (param==header.parameters.end() || (!shifting && param->type.overflow!=OverflowPolicy::Checked)) return {};
        const bool up=!shifting && ((test.op==Op::Less || test.op==Op::LessEqual)!=reversed);
        const bool inclusive=test.op==Op::LessEqual || test.op==Op::GreaterEqual;
        // Flip the sign bit to map signed comparisons to unsigned distances.
        const auto width=param->type.is_big_integer()?64:param->type.bits;
        const U sign=param->type.is_signed()?U{1}<<(width-1):0;
        std::optional<U> start,step;
        bool valid=true,uniform=true;
        std::vector<std::pair<Reg,bool>> pending;
        for (auto [from,r]:inputs.at(counter)) {
            if (owner[from]==h) pending.emplace_back(r,false);
            else if (shifting && !start) start=mask_width(r,width);
            else if (auto c=literal(r);c && !start) start=*c^sign;
            else valid=false;
        }
        if (!valid || !start) return {};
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
                       it->second->op==(shifting?Op::Shr:up?Op::Add:Op::Sub)) {
                const auto& inst=*it->second;
                const auto& args=inst.operands;
                const auto side=!inst.literal && up && literal(args[0])?0:1;
                auto delta=inst.literal?bits(*inst.literal):literal(args[side]);
                if (shifting) {
                    const auto it=defs.find(args[1]);
                    if (it==defs.end() || it->second->op!=Op::Constant) return {};
                    const auto shifted=numeric::shift_bound(param->type,*it->second->literal);
                    if (!shifted) return {};
                    delta=width-shifted->bits;
                }
                if (!delta || !*delta || (*delta&sign)) valid=false;
                else {
                    if (step && *step!=*delta) uniform=false;
                    step=std::min(step.value_or(*delta),*delta);
                    pending.emplace_back(args[1-side],true);
                }
            } else valid=false;
        }
        if (!valid || !reached || !step) return {};
        // A dependent upper (lower) limit can use the largest (smallest)
        // value reached by the outer counter, even with unequal advances.
        const U stop=dependent?(up==outer->up?outer->last:outer->start):(*limit^sign);
        const U lo=up?*start:stop,hi=up?stop:*start;
        U trips=0,last=*start;
        if (lo<hi || (lo==hi && inclusive)) {
            const U extra=(hi-lo-(inclusive?0:1)) / *step;
            if (extra>UINT64_MAX-2) return {};
            trips=extra+1;
            if (uniform) {
                const U distance=extra * *step; // at most hi-lo
                last=up?*start+distance:*start-distance;
            } else if (inclusive) last=stop;
            else last=up?stop-1:stop+1;
        }
        const U starts=outer?outer->bodies:1;
        // Count successful guard tests separately from final tests. When
        // both counters start together and advance in equal increments,
        // iteration k (zero-based) performs at most k or k+1 inner trips.
        U x=starts,y=trips,groups=1;
        if (dependent && outer->uniform && up==outer->up &&
            *start==outer->start && *step==outer->step && outer->trips) {
            x=outer->trips;
            y=inclusive?x+1:x-1;
            if (x%2==0) x/=2;
            else y/=2;
            groups=outer->starts;
        }
        if (x && y>UINT64_MAX/x) return {};
        const U count=x*y;
        if (groups && count>(UINT64_MAX-starts)/groups) return {};
        const U bodies=count*groups;
        return Loop{counter,*start,*step,last,trips,starts,bodies,up,uniform,!shifting};
    };
    // Short-circuit operands rejoin through Boolean block parameters.
    // Prove that assuming a comparison false excludes *every* path to
    // the body, even paths that skipped the comparison altogether.
    auto compound=[&](BlockId h,const Loop* outer,const std::vector<BlockId>& component)
            ->std::optional<Loop> {
        std::vector<BlockId> prefix;
        Origins origins;
        for (const auto& p:f.blocks[h].parameters) origins.emplace(p.id,p.id);
        for (auto id:component) {
            // Stop before any possible inner loop. Even its first visit
            // must be excluded when the outer comparison fails.
            if (id!=h && std::any_of(predecessors[id].begin(),predecessors[id].end(),
                    [&](BlockId pred){return rank[pred]<=rank[id];})) break;
            const auto& block=f.blocks[id];
            if (id!=h) for (const auto& p:block.parameters) {
                std::optional<Reg> source;
                for (auto arg:inputs.at(p.id)) {
                    const auto it=origins.find(arg.value);
                    if (it==origins.end() || (source && *source!=it->second)) {
                        source.reset();
                        break;
                    }
                    source=it->second;
                }
                if (source) origins.emplace(p.id,*source);
            }
            prefix.push_back(id);
            if (std::any_of(block.exit.edges.begin(),block.exit.edges.end(),
                    [&](const Edge& e){return owner[e.target]!=h;})) break;
        }
        auto required=[&](Reg comparison) {
            std::unordered_set<BlockId> reached{h};
            std::unordered_set<Reg> negative{comparison};
            for (auto id:prefix) {
                if (!reached.erase(id)) continue;
                const auto& block=f.blocks[id];
                for (const auto& inst:block.instructions)
                    if (inst.op==Op::Constant && inst.result.type.kind==TypeKind::Bool &&
                        inst.literal->bits.isZero()) negative.insert(inst.result.id);
                const auto& exit=block.exit;
                for (std::size_t k=0;k<exit.edges.size();++k) {
                    const auto& edge=exit.edges[k];
                    if (owner[edge.target]!=h) continue;
                    if (exit.kind==ExitKind::Branch && k==0 && negative.contains(*exit.value)) continue;
                    if (rank[edge.target]>=rank[id]) return false;
                    // A join keeps false only if every feasible incoming
                    // argument is false, including parallel branch edges.
                    const bool first=reached.insert(edge.target).second;
                    const auto& params=f.blocks[edge.target].parameters;
                    for (std::size_t j=0;j<params.size();++j) {
                        if (params[j].type.kind!=TypeKind::Bool) continue;
                        const Reg arg=edge.arguments[j];
                        const bool known=negative.contains(arg) || (k==1 && exit.value==arg);
                        if (!known) negative.erase(params[j].id);
                        else if (first) negative.insert(params[j].id);
                    }
                }
            }
            // Any pending successor could still enter the body.
            return reached.empty();
        };
        // Shortlist comparisons on the path taking each true edge. This
        // skips alternatives in a long OR chain. Only required() can
        // certify a candidate, and it still examines both branches.
        BlockId next=h;
        for (auto id:prefix) {
            if (id!=next) continue;
            const auto& block=f.blocks[id];
            for (const auto& inst:block.instructions) {
                if (!is_ordering(inst.op) && inst.op!=Op::NotEqual) continue;
                auto loop=analyze(h,outer,inst,origins,false);
                if (!loop) loop=analyze(h,outer,inst,origins,true);
                if (loop && required(inst.result.id)) return loop;
            }
            if (block.exit.edges.empty()) break;
            next=block.exit.edges.front().target;
        }
        return {};
    };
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
        const auto& exit=f.blocks[h].exit;
        if (!single || exit.kind!=ExitKind::Branch || owner[exit.edges[0].target]!=h) continue;
        // Descending DFS finish order is topological before any backedge.
        std::sort(component.begin()+1,component.end(),[&](BlockId a,BlockId b){
            return rank[a]>rank[b];
        });
        const Loop* outer=parent[h] && loops.contains(*parent[h])?&loops.at(*parent[h]):nullptr;
        std::optional<Loop> loop;
        if (owner[exit.edges[1].target]==h) loop=compound(h,outer,component);
        else if (defs.contains(*exit.value)) {
            const auto& test=*defs.at(*exit.value);
            loop=analyze(h,outer,test,{},false);
            if (!loop) loop=analyze(h,outer,test,{},true);
        }
        if (loop) {
            const U visits=loop->starts+loop->bodies;
            if (parent[h] && !outer) result.per_entry[h]=visits;
            else {
                result.total[h]=visits;
                loops.emplace(h,*loop);
            }
        }

        // Removing the sole entry splits its body into SCCs executed at
        // most once per successful test. The original DFS entered through
        // h, so removing edges back to h leaves the body finish order valid.
        // Process that body before moving on to any downstream component.
        for (std::size_t i=component.size();i>1;--i) {
            const auto id=component[i-1];
            owner[id].reset();
            parent[id]=h;
            order.push_back(id);
        }
    }
    return result;
}
} // namespace lang::detail
