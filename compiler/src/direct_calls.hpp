#pragma once
#include "lang/mir.hpp"
#include <map>
#include <set>

namespace lang {
// Keep MIR identities until presentation, including lifted and specialized functions.
struct DirectCalls {
    using Names=std::set<std::string>;
    std::map<std::string,Names> callers,callees;
    Names indirect;

    explicit DirectCalls(const VerifiedModule& input) {
        for (const auto& fn:input.get().functions) {
            auto edge=[&](const std::string& target) {
                callers[target].insert(fn.name);
                callees[fn.name].insert(target);
            };
            for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
                if (inst.op==Op::CallIndirect) indirect.insert(fn.name);
                if (inst.op==Op::Call) edge(inst.callee);
                for (const auto& task:inst.task_callees) edge(task);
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
