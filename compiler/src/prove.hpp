#pragma once
#include "lang/mir.hpp"

namespace lang {
enum class RangePredicate { None, All, Any };
RangePredicate range_predicate(const VerifiedModule& module,const Function& fn);
bool prove_induction(const VerifiedModule& module,const Function& fn,bool check_paths=false);

// Prove executable contracts of a single verified MIR function, or throw
// a diagnostic. No persisted proof state and no change to runtime checks.
std::string prove_contracts(const VerifiedModule& module,const Function& function);

// Re-prove against this exact module and reverify the detached rewrite.
std::size_t elide_proven_ranges(VerifiedModule& module);
}
