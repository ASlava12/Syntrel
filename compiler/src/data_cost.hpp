#pragma once
#include <unordered_set>
#include <unordered_map>
#include "lang/mir.hpp"
#include "lang/data_profile.hpp"

namespace lang::detail {
std::unordered_set<Reg> growing_copies(const Function& fn);
WorkOperation work_operation(Op op);
std::string_view list_operation(Op op);
bool collection_update(const Instruction& inst);

// Only an unchanged visible input can carry attribution across a call.
inline std::size_t forwarded_parameter(const Function& fn,const Instruction& call,std::size_t arg) {
    auto index=call_argument_offset(call.op)+arg-1;
    if (index>=call.operands.size()) return 0;
    for (std::size_t j=0;j<fn.visible_parameter_count();++j)
        if (fn.parameters[j].id==call.operands[index]) return j+1;
    return 0;
}

// Only a directly supplied index has a caller to blame. In particular,
// a literal or a computed value must not inherit another operand's site.
inline std::size_t index_parameter(const Function& fn,const Instruction& inst) {
    switch (inst.op) {
    case Op::Index: case Op::CheckIndex: case Op::ReplaceIndex:
    case Op::ListInsert: case Op::ListRemove:
        if (!inst.literal && inst.operands.size()>1)
            for (std::size_t j=0;j<fn.visible_parameter_count();++j)
                if (fn.parameters[j].id==inst.operands[1]) return j+1;
        break;
    default:break;
    }
    return 0;
}

// Keyed by the update's unique result register across the function.
struct ListOwner {
    std::vector<RelatedSpan> notes;
    bool conditional{};
    std::size_t parameter{}; // one-based visible argument, zero for other origins
    std::vector<RelatedSpan> nonlocal;
    const auto& for_detach(bool from_outside) const {return from_outside?nonlocal:notes;}
};
using ListOwners=std::unordered_map<Reg,ListOwner>;
ListOwners list_owners(const VerifiedModule& module,const Function& fn);

// A source explanation only. Never used to authorize storage reuse.
std::vector<RelatedSpan> previous_value_uses(const VerifiedModule& module,const Function& fn,
                                             BlockId block,std::size_t pc);
}
