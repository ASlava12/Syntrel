#pragma once
#include "lang/mir.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace lang::detail {
// Inclusive upper bounds for UInt[64] registers in verified MIR. Each block
// is visited once. A predecessor not yet visited (including a loop backedge)
// contributes the full domain. A fresh comparison can refine it again.
inline std::unordered_set<Reg> proven_array_indices(const Function& f) {
    using U=std::uint64_t;
    struct Incoming {
        std::size_t pending{};
        std::vector<U> upper;
    };
    std::vector<Incoming> incoming(f.blocks.size());
    std::unordered_map<Reg,const Type*> types;
    for (const auto& p:f.parameters) types.emplace(p.id,&p.type);
    for (const auto& b:f.blocks)
        for (const auto& edge:b.exit.edges) ++incoming[edge.target].pending;
    std::unordered_set<Reg> proven;
    std::unordered_map<Reg,U> upper;
    std::unordered_map<Reg,U> constants;
    auto bound=[&](Reg r) -> U {
        auto it=upper.find(r);
        return it==upper.end()?UINT64_MAX:it->second;
    };
    auto u64=[](const Type& t){return t.kind==TypeKind::Unsigned && t.bits==64;};
    for (std::size_t n=0;n<f.blocks.size();++n) {
        upper.clear();
        constants.clear();
        const auto& b=f.blocks[n];
        auto& in=incoming[n];
        for (std::size_t i=0;i<b.parameters.size();++i) {
            const auto& p=b.parameters[i];
            types.emplace(p.id,&p.type);
            if (!in.pending && !in.upper.empty() && u64(p.type)) upper.emplace(p.id,in.upper[i]);
        }
        const Instruction* test=nullptr;
        for (const auto& inst:b.instructions) {
            const auto id=inst.result.id;
            types.emplace(id,&inst.result.type);
            const auto& args=inst.operands;
            if (b.exit.kind==ExitKind::Branch && b.exit.value==id) test=&inst;
            if (inst.op==Op::Index || inst.op==Op::CheckIndex || inst.op==Op::ReplaceIndex) {
                const auto& a=*types.at(args[0]);
                if (a.is_array() && !a.indirect_array() && u64(*types.at(args[1]))) {
                    const auto hi=bound(args[1]);
                    if (hi<a.extent) proven.insert(id);
                    // The checked result is available only on success.
                    if (inst.op==Op::CheckIndex && a.extent)
                        upper.emplace(id,std::min<U>(hi,a.extent-1));
                }
            }
            if (!u64(inst.result.type)) continue;
            if (inst.op==Op::Constant || inst.op==Op::ArrayLength) {
                const U value=inst.op==Op::Constant?inst.literal->bits.getZExtValue():types.at(args[0])->extent;
                constants.emplace(id,value);
                upper.emplace(id,value);
            } else if (inst.op==Op::Add || inst.op==Op::Sub) {
                const auto x=bound(args[0]),y=bound(args[1]);
                if (inst.op==Op::Add && x<=UINT64_MAX-y) upper.emplace(id,x+y);
                if (inst.op==Op::Sub && constants.contains(args[0]) && y<=x) {
                    const auto delta=constants.contains(args[1])?y:0;
                    upper.emplace(id,x-delta);
                    if (constants.contains(args[1])) constants.emplace(id,x-delta);
                }
            }
        }
        for (std::size_t k=0;k<b.exit.edges.size();++k) {
            const auto& e=b.exit.edges[k];
            auto& target=incoming[e.target];
            --target.pending;
            if (e.target<=n) continue;
            if (target.upper.empty()) target.upper.resize(e.arguments.size());
            // On true edges x < y and x <= y bound x. On false edges
            // they bound y, with strictness inverted. Swap x,y for >,>=.
            std::optional<Reg> refined;
            U cap=UINT64_MAX;
            if (test && is_ordering(test->op) && test->operands.size()==2 &&
                u64(*types.at(test->operands[0]))) {
                const bool reversed=test->op==Op::Greater || test->op==Op::GreaterEqual;
                const bool strict=test->op==Op::Less || test->op==Op::Greater;
                const unsigned side=reversed^(k!=0);
                refined=test->operands[side];
                const auto limit=bound(test->operands[1-side]);
                if (strict==(k==0)) {
                    if (limit) cap=limit-1;
                } else cap=limit;
            }
            // Merge parallel edges independently, even at the same target.
            for (std::size_t i=0;i<e.arguments.size();++i) {
                const auto r=e.arguments[i];
                auto hi=bound(r);
                if (refined==r) hi=std::min(hi,cap);
                target.upper[i]=std::max(target.upper[i],hi);
            }
        }
    }
    return proven;
}
}
