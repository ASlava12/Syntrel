#pragma once
#include "lang/mir.hpp"
#include <unordered_map>
#include <unordered_set>

namespace lang::detail {
// Candidate list registers are fresh allocations or block parameters with
// exclusively fresh incoming values. Propagate uncertainty forward through
// joins and loop backedges. Last use is checked separately by MIR liveness.
inline std::unordered_set<Reg> exclusive_lists(const Function& f) {
    std::unordered_set<Reg> candidates;
    for (const auto& block:f.blocks) {
        for (const auto& p:block.parameters) if (p.type.is_list()) candidates.insert(p.id);
        for (const auto& i:block.instructions)
            if (creates_local_list(i.op) && i.result.type.is_list())
                candidates.insert(i.result.id);
    }
    std::unordered_map<Reg,std::vector<Reg>> flow;
    std::vector<Reg> lost;
    auto escape=[&](Reg r) {if (candidates.erase(r)) lost.push_back(r);};
    for (const auto& block:f.blocks) {
        for (const auto& i:block.instructions) {
            // These operations cannot retain the list itself. An element
            // projection may share a child, which has its own ownership.
            bool reads=is_list_append(i.op) || i.op==Op::ListLength || i.op==Op::ListToArray ||
                       i.op==Op::Index || i.op==Op::GetIndex || i.op==Op::CheckIndex;
            for (std::size_t n=reads?1:0;n<i.operands.size();++n) escape(i.operands[n]);
        }
        for (const auto& edge:block.exit.edges) {
            const auto& params=f.blocks.at(edge.target).parameters;
            std::unordered_set<Reg> seen;
            for (std::size_t i=0;i<params.size();++i) if (params[i].type.is_list()) {
                auto from=edge.arguments.at(i),to=params[i].id;
                if (!seen.insert(from).second) escape(from);
                if (candidates.contains(from)) flow[from].push_back(to);
                else escape(to);
            }
        }
    }
    while (!lost.empty()) {
        auto r=lost.back();lost.pop_back();
        if (auto it=flow.find(r);it!=flow.end()) for (auto next:it->second) escape(next);
    }
    return candidates;
}
}
