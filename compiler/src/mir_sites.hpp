#pragma once
#include "lang/mir.hpp"

namespace lang::detail {
// Keep cache relocation and REPL source versioning on the same set of sites.
template<class Visitor> void visit_sites(Function& fn,const Visitor& visit) {
    visit(fn.span);
    visit(fn.effect_span);
    if (fn.entry_attribute) visit(*fn.entry_attribute);
    for (auto& call:fn.contract_effect_calls) visit(call.span);
    for (auto& reference:fn.reference_effects) visit(reference.span);
    for (auto& block:fn.blocks) {
        visit(block.exit.span);
        for (auto& inst:block.instructions) {
            visit(inst.span);
            for (auto& site:inst.argument_sites) visit(site);
        }
    }
}
}
