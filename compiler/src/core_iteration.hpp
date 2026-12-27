#pragma once
#include "lang/hir.hpp"

namespace lang::hir {
// Parser-independent, immutable core library templates. Only requested
// generic specializations generate MIR/machine code.
const Program& core_iteration_program();
std::optional<Definition> indexed_skip_prefix(const Definition& pattern,const Type& cursor);
}
