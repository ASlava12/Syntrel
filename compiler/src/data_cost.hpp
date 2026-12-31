#pragma once
#include <unordered_set>
#include "lang/mir.hpp"
#include "lang/data_profile.hpp"

namespace lang::detail {
std::unordered_set<Reg> growing_copies(const Function& fn);
WorkOperation work_operation(Op op);
std::string_view list_operation(Op op);
bool collection_update(const Instruction& inst);

// A source explanation only. Never used to authorize storage reuse.
std::vector<RelatedSpan> previous_value_uses(const VerifiedModule& module,const Function& fn,
                                             BlockId block,std::size_t pc);
}
