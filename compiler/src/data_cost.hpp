#pragma once
#include "lang/mir.hpp"

namespace lang::detail {
bool collection_update(const Instruction& inst);

// A source explanation only. Never used to authorize storage reuse.
std::vector<RelatedSpan> previous_value_uses(const VerifiedModule& module,const Function& fn,
                                             BlockId block,std::size_t pc);
}
