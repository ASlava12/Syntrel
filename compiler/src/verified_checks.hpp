#pragma once
#include "lang/mir.hpp"
#include <unordered_set>

namespace lang::detail {
struct CheckExplanation {
    Span site;
    std::string kind,reason;
    bool removed;
    std::vector<Span> contracts,branches;
};
// Reconstruct from the exact verified function about to be lowered.
// Neither source annotations nor serialized proof claims authorize an omission.
std::unordered_set<Reg> verify_native_checks(const Function&,std::vector<CheckExplanation>* report=nullptr);
}
