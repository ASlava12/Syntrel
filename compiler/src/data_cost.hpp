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

// Keyed by the update's unique result register across the function.
struct ListOwner {
    std::vector<RelatedSpan> notes;
    bool conditional{};
};
using ListOwners=std::unordered_map<Reg,ListOwner>;
ListOwners list_owners(const VerifiedModule& module,const Function& fn);

// A source explanation only. Never used to authorize storage reuse.
std::vector<RelatedSpan> previous_value_uses(const VerifiedModule& module,const Function& fn,
                                             BlockId block,std::size_t pc);
}
