#pragma once
#include "lang/mir.hpp"
#include <unordered_map>

namespace lang::detail {
// First pass of Kosaraju on a closed register graph. Nodes start unvisited.
// Explicit frames keep long, compiler-generated chains off the native stack.
template<class Node>
std::vector<Reg> register_finish_order(std::unordered_map<Reg,Node>& nodes) {
    std::vector<Reg> order;
    std::vector<std::pair<Reg,std::size_t>> stack;
    for (auto& [root,node]:nodes) {
        if (node.visited) continue;
        node.visited=true;
        stack.emplace_back(root,0);
        while (!stack.empty()) {
            auto& [id,next]=stack.back();
            const auto& users=nodes.at(id).users;
            if (next==users.size()) {
                order.push_back(id);
                stack.pop_back();
            } else {
                auto dest=users[next++];
                if (nodes.at(dest).visited) continue;
                nodes.at(dest).visited=true;
                stack.emplace_back(dest,0);
            }
        }
    }
    return order;
}
}
