#include "data_cost.hpp"
#include "register_order.hpp"
#include <algorithm>
#include <deque>
#include <unordered_map>
#include <unordered_set>

namespace lang::detail {
WorkOperation work_operation(Op op) {
    switch (op) {
    case Op::List: return WorkOperation::Literal;
    case Op::Add: return WorkOperation::Concat;
    case Op::ListAppend: case Op::ListAppendCow: return WorkOperation::Append;
    case Op::ListInsert: return WorkOperation::Insert;
    case Op::ListRemove: return WorkOperation::Remove;
    case Op::ReplaceIndex: return WorkOperation::Replace;
    case Op::Slice: case Op::TrySlice: return WorkOperation::Slice;
    case Op::Equal: case Op::NotEqual: return WorkOperation::Compare;
    case Op::ProcessPipeline: return WorkOperation::Pipeline;
    default: return WorkOperation::Array;
    }
}
std::string_view list_operation(Op op) {
    return work_name(work_operation(op));
}
bool collection_update(const Instruction& inst) {
    return inst.op==Op::ListAppend || inst.op==Op::ListAppendCow ||
        inst.op==Op::ListInsert || inst.op==Op::ListRemove ||
        (inst.op==Op::ReplaceIndex && inst.result.type.heap_sequence()) ||
        (inst.op==Op::Add && inst.result.type.is_list());
}

// A CFG loop alone says nothing about growth. Track only edges that preserve
// a sequence or extend it, including block argument renaming. Registers are
// unique within a verified function. Resets, slices and calls break the chain.
std::unordered_set<Reg> growing_copies(const Function& fn) {
    struct Node {
        std::vector<Reg> users,inputs;
        bool visited{};
        std::size_t component{};
    };
    std::unordered_map<Reg,Node> nodes;
    std::vector<std::pair<Reg,Reg>> copies;
    auto link=[&](Reg from,Reg to,bool copy=false) {
        nodes[from].users.push_back(to);
        nodes[to].inputs.push_back(from);
        if (copy) copies.emplace_back(from,to);
    };
    std::unordered_set<Reg> empty,zero;
    for (const auto& block:fn.blocks) {
        for (const auto& inst:block.instructions) {
            const auto& type=inst.result.type;
            if (inst.op==Op::Constant && type.is_integer() && inst.literal->bits.isZero())
                zero.insert(inst.result.id);
            if (!type.is_blob() && !type.is_list()) continue;
            const auto id=inst.result.id;
            const auto& args=inst.operands;
            if ((inst.op==Op::Constant && (type.is_blob()?inst.literal->data.size()==0:inst.literal->items().empty())) ||
                (inst.op==Op::List && args.empty())) empty.insert(id);
            if (inst.op==Op::Add) {
                // A transferred list can keep the left storage. It still has
                // to copy the right operand when prepending to an accumulator.
                link(args[0],id,!empty.contains(args[1]) && (type.is_blob() || inst.transferred.empty()));
                link(args[1],id,!empty.contains(args[0]));
            } else if (inst.op==Op::ListAppend || inst.op==Op::ListAppendCow || inst.op==Op::ListInsert) {
                // Inserting at zero shifts the full list even with unique storage.
                bool front=inst.op==Op::ListInsert && zero.contains(args[1]);
                link(args.front(),id,front || inst.transferred.empty());
            }
        }
        for (const auto& edge:block.exit.edges) {
            const auto& params=fn.blocks[edge.target].parameters;
            for (std::size_t i=0;i<params.size();++i)
                if (params[i].type.is_blob() || params[i].type.is_list())
                    link(edge.arguments[i],params[i].id);
        }
    }
    if (copies.empty()) return {};

    // Iterative Kosaraju. A costly edge is recurrent iff both ends are
    // in the same strongly connected component of the value-flow graph.
    auto order=register_finish_order(nodes);
    std::vector<Reg> pending;
    std::size_t component=0;
    for (auto it=order.rbegin();it!=order.rend();++it) {
        if (nodes.at(*it).component) continue;
        nodes.at(*it).component=++component;
        pending.push_back(*it);
        while (!pending.empty()) {
            auto id=pending.back();
            pending.pop_back();
            for (auto arg:nodes.at(id).inputs) {
                auto& input=nodes.at(arg);
                if (input.component) continue;
                input.component=component;
                pending.push_back(arg);
            }
        }
    }
    std::unordered_set<Reg> result;
    for (auto [from,to]:copies)
        if (nodes.at(from).component==nodes.at(to).component) result.insert(to);
    return result;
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
    auto scan=[&](BlockId id,std::size_t begin,Index& index,bool source_only=false) {
        const auto& block=fn.blocks[id];
        for (auto i=begin;i<block.instructions.size();++i) {
            const auto& inst=block.instructions[i];
            for (std::size_t j=0;j<inst.operands.size();++j) {
                if (source_only && inst.operands[j]!=source) continue;
                index.reads.try_emplace(inst.operands[j],Use{&inst.span,inst.op==Op::Call?&inst:nullptr,
                                                            j,inst.op==Op::ListLength});
                if (source_only) return;
            }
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
    // Only the original register can be queried in this suffix.
    scan(start,after,tail,true);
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

// One lifetime per outer list, shared across consuming updates that
// preserve all old elements. Other transfers and block exits end the proof.
// Keep the original capture span even across a long series of appends.
ListOwners list_owners(const Block& block) {
    ListOwners result;
    struct Holder {std::size_t lifetime; const Span* span;};
    std::vector<bool> live;
    std::unordered_map<Reg,std::size_t> lifetimes;
    std::unordered_map<Reg,std::vector<Holder>> holders;
    auto drop=[&](Reg value) {
        if (auto node=lifetimes.extract(value);node) live[node.mapped()]=false;
    };
    auto release=block.releases.begin();
    for (std::size_t pc=0;pc<block.instructions.size();++pc) {
        const auto& inst=block.instructions[pc];
        while (release!=block.releases.end() && release->first==pc) {
            drop(release->second);
            ++release;
        }
        if (!inst.transferred.empty() && collection_update(inst) && inst.op!=Op::ListAppend) {
            if (auto it=holders.find(inst.operands.front());it!=holders.end()) {
                auto& stack=it->second;
                while (!stack.empty() && !live[stack.back().lifetime]) stack.pop_back();
                if (!stack.empty())
                    result.emplace(pc,RelatedSpan{"another list retains this value here",*stack.back().span});
            }
        }
        const bool append=inst.op==Op::ListAppend || inst.op==Op::ListAppendCow || inst.op==Op::ListInsert;
        const bool nested=inst.result.type.is_list() && inst.result.type.elements.front().is_list();
        for (auto i:inst.transferred) {
            auto value=inst.operands[i];
            if (i==0 && nested && (append || inst.op==Op::Add)) {
                if (auto node=lifetimes.extract(value);node) {
                    node.key()=inst.result.id;
                    lifetimes.insert(std::move(node));
                }
            } else drop(value);
        }
        if (!nested) continue;
        auto retain=[&](Reg value) {
            auto [it,fresh]=lifetimes.try_emplace(inst.result.id,live.size());
            if (fresh) live.push_back(true);
            holders[value].push_back({it->second,&inst.span});
        };
        // Mixed literals can contain expanded runs rather than direct elements.
        if (inst.op==Op::List && !inst.index) {
            for (auto value:inst.operands) retain(value);
        } else if (append || inst.op==Op::ReplaceIndex) {
            retain(inst.operands.back());
        }
    }
    return result;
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
