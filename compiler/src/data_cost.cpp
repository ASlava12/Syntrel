#include "data_cost.hpp"
#include <algorithm>
#include <deque>
#include <unordered_map>
#include <unordered_set>

namespace lang::detail {
bool collection_update(const Instruction& inst) {
    return inst.op==Op::ListAppend || inst.op==Op::ListAppendCow ||
        inst.op==Op::ListInsert || inst.op==Op::ListRemove ||
        (inst.op==Op::ReplaceIndex && inst.result.type.heap_sequence()) ||
        (inst.op==Op::Add && inst.result.type.is_list());
}

namespace {
struct Use {
    const Span* span{};
    const Instruction* call{};
    std::size_t operand{};
    bool length{};
    bool conditional{};
};
struct Position {
    BlockId block;
    Reg reg;
};
struct Index {
    std::unordered_map<Reg,Use> reads;
    std::unordered_map<Reg,std::vector<Position>> forwards;
    std::unordered_set<Reg> visited;
};

// Follow only identity-preserving transfers. A join can have other inputs:
// tracing every use of its predecessor's register would miss the renaming.
// Index each reached block once, even when many parameters alias a value.
Use first_read(const Function& fn,BlockId start,std::size_t after,Reg source) {
    bool global=false;
    for (std::size_t i=0;i<fn.parameters.size();++i)
        if (fn.parameters[i].id==source && !fn.entry_local(i)) global=true;
    std::unordered_map<BlockId,Index> blocks;
    std::deque<Position> pending;
    auto scan=[&](BlockId id,std::size_t begin,Index& index) {
        const auto& block=fn.blocks[id];
        for (auto i=begin;i<block.instructions.size();++i) {
            const auto& inst=block.instructions[i];
            for (std::size_t j=0;j<inst.operands.size();++j)
                index.reads.try_emplace(inst.operands[j],Use{&inst.span,inst.op==Op::Call?&inst:nullptr,
                                                            j,inst.op==Op::ListLength});
        }
        if (block.exit.value) index.reads.try_emplace(*block.exit.value,Use{&block.exit.span});
        for (const auto& edge:block.exit.edges) {
            const auto& params=fn.blocks[edge.target].parameters;
            for (std::size_t i=0;i<edge.arguments.size();++i)
                index.forwards[edge.arguments[i]].push_back({edge.target,params[i].id});
            // Function inputs can be read directly in successors with no edge argument.
            if (global) index.forwards[source].push_back({edge.target,source});
        }
    };
    auto visit=[&](const Index& index,Reg reg) -> Use {
        if (auto read=index.reads.find(reg);read!=index.reads.end()) return read->second;
        if (auto next=index.forwards.find(reg);next!=index.forwards.end())
            pending.insert(pending.end(),next->second.begin(),next->second.end());
        return {};
    };
    // A back edge may re-enter the starting block before the update.
    Index tail;
    scan(start,after,tail);
    if (auto use=visit(tail,source);use.span) return use;
    while (!pending.empty()) {
        auto [block,reg]=pending.front();
        pending.pop_front();
        auto [it,fresh]=blocks.try_emplace(block);
        auto& index=it->second;
        if (fresh) scan(block,0,index);
        if (!index.visited.insert(reg).second) continue;
        if (auto use=visit(index,reg);use.span) {
            use.conditional=true;
            return use;
        }
    }
    return {};
}
}

std::vector<RelatedSpan> previous_value_uses(const VerifiedModule& module,const Function& fn,
                                             BlockId block,std::size_t pc) {
    const auto& site=fn.blocks[block].instructions[pc];
    if (!collection_update(site) || !site.transferred.empty()) return {};
    auto use=first_read(fn,block,pc+1,site.operands.front());
    std::vector<RelatedSpan> notes;
    std::vector<std::pair<const Function*,Reg>> seen;
    while (use.span && notes.size()<4) {
        std::string label=notes.empty()?"previous value":"parameter";
        label+=use.conditional?" may be used here":" used here";
        if (use.length) label+=" (if only the length is needed, save length() before the update)";
        notes.push_back({std::move(label),*use.span});
        if (!use.call || notes.size()==4) break;
        const auto& callee=module.function(use.call->callee);
        auto reg=callee.parameters.at(use.operand).id;
        auto key=std::pair{&callee,reg};
        if (std::find(seen.begin(),seen.end(),key)!=seen.end()) break;
        seen.push_back(key);
        use=first_read(callee,0,0,reg);
    }
    return notes;
}
}
