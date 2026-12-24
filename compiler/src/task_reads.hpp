#pragma once
#include "lang/mir.hpp"
#include <bit>
#include "lang/task_budget.hpp"

namespace lang::detail {
// Read-capable tasks get disjoint credits, in spawn order. The same plan
// drives the interpreter, native lowering and incremental dependency key.
struct TaskReads {
    unsigned mask{};
    static bool eligible(const Function& fn) {return fn.published_effects() & effect_io;}
    template<class Lookup>
    TaskReads(const Instruction& group,Lookup lookup) {
        for (unsigned i=0;i<group.task_callees.size();++i)
            if (eligible(lookup(group.task_callees[i]))) mask|=1u<<i;
    }
    bool enabled(unsigned i) const {return mask & (1u<<i);}
    unsigned count() const {return std::popcount(mask);}
    unsigned rank(unsigned i) const {return std::popcount(mask & ((1u<<i)-1));}
    uint64_t share(uint64_t bytes,unsigned i) const {
        return enabled(i)?tasks::share(bytes,rank(i),count()):0;
    }
};
}
