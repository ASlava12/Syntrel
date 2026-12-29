#pragma once
#include "lang/mir.hpp"

namespace lang {
bool prove_induction(const VerifiedModule& module,const Function& fn);

// Prove executable contracts of a single verified MIR function, or throw
// a diagnostic. No persisted proof state and no change to runtime checks.
std::string prove_contracts(const VerifiedModule& module,const Function& function);
}
