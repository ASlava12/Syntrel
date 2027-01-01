#pragma once
#include "lang/mir.hpp"
#include <map>
#include <set>

namespace lang {
// A standalone, argument-free test starts with no external callable values.
// Verified MIR forbids callable constants. Every target, even one passed
// through a container or returned by a helper, must originate at a reachable
// FunctionRef or ClosureCreate. Follow every creation, including unused ones.
// These are dependency edges, not evidence that the callback was invoked.
enum class CallEdges { Direct, TestDependencies };
inline void visit_call_edges(const Instruction& inst,CallEdges edges,auto&& visit) {
    if (inst.op==Op::Call || (edges==CallEdges::TestDependencies &&
        (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate))) visit(inst.callee);
    for (const auto& task:inst.task_callees) visit(task);
}

// Keep MIR identities until presentation, including lifted and specialized functions.
struct DirectCalls {
    using Names=std::set<std::string>;
    std::map<std::string,Names> callers,callees;
    Names indirect;

    explicit DirectCalls(const VerifiedModule& input,CallEdges edges=CallEdges::Direct) {
        for (const auto& fn:input.get().functions) {
            auto edge=[&](const std::string& target) {
                callers[target].insert(fn.name);
                callees[fn.name].insert(target);
            };
            for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
                if (inst.op==Op::CallIndirect) indirect.insert(fn.name);
                visit_call_edges(inst,edges,edge);
            }
        }
    }

    Names affected(Names seen) const {
        std::vector<std::string> pending(seen.begin(),seen.end());
        while (!pending.empty()) {
            auto current=std::move(pending.back());
            pending.pop_back();
            if (auto it=callers.find(current);it!=callers.end())
                for (const auto& parent:it->second)
                    if (seen.insert(parent).second) pending.push_back(parent);
        }
        return seen;
    }
};
}
