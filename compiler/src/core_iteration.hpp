#pragma once
#include "lang/hir.hpp"

namespace lang::hir {
// Parser-independent, immutable core library templates. Only requested
// generic specializations generate MIR/machine code.
const Program& core_iteration_program();
}
