#pragma once
#include "lang/mir.hpp"
#include <map>

namespace lang::detail {
using CallbackBounds=std::map<std::string,EffectMask>;

// A lower bound only. Never use these masks to authorize a call.
std::vector<EffectMask> grounded_effects(const Module& module,std::size_t remaining);

// Raw MIR clients still receive a diagnostic. Only source compilation can
// rebuild the affected callable types and submit them for full verification.
struct RefineCallbacks : Diagnostic {
    CallbackBounds bounds;
    std::size_t work{},limit;
    RefineCallbacks(const Span& site,std::size_t budget)
        :Diagnostic("E_EFFECT","inferred callback needs additional effects",site),limit(budget) {}
};

template<class Build>
auto infer_callbacks(Build build) {
    CallbackBounds bounds;
    // Bound all speculative refinements together by the ordinary
    // effect-work quota, independently of the final verification.
    std::size_t spent=0;
    for (;;) {
        try {
            return build(bounds);
        } catch (const RefineCallbacks& next) {
            if (next.work>next.limit-spent)
                throw Diagnostic("E_LIMIT","callback effect inference exhausted the effect work budget",next.span);
            spent+=next.work;
            bool changed=false;
            for (const auto& [target,mask]:next.bounds) {
                auto& known=bounds[target];
                changed|=(mask&~known)!=0;
                known|=mask;
            }
            if (!changed) throw;
        }
    }
}
}
