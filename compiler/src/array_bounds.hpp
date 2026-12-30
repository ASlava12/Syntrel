#pragma once
#include "lang/mir.hpp"
#include <algorithm>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace lang::detail {
namespace array_bounds {
using U=std::uint64_t;
inline bool u64(const Type& t) { return t.kind==TypeKind::Unsigned && t.bits==64; }

// A zero modulus is one exact value, modulus one admits every value.
// Other residues are canonical. Missing facts mean no value has arrived yet.
struct Congruence {
    U residue{},modulus{1};
    bool operator==(const Congruence&) const = default;

    Congruence join(Congruence other) const {
        const U diff=residue>other.residue?residue-other.residue:other.residue-residue;
        const U m=std::gcd(std::gcd(modulus,other.modulus),diff);
        return {m?residue%m:residue,m};
    }
    Congruence plus(U step) const {
        // Only the success path of checked addition reaches a use.
        if (!modulus) return step<=UINT64_MAX-residue?Congruence{residue+step,0}:Congruence{};
        step%=modulus;
        const auto room=modulus-residue;
        return {step>=room?step-room:residue+step,modulus};
    }
    U tighten(U hi) const {
        if (hi<residue) return hi; // Contradictory facts give no extra proof.
        return modulus?hi-(hi-residue)%modulus:residue;
    }
};

// Solve congruences separately from intervals. A loop input can only
// widen from exact to a positive modulus and then to proper divisors.
// Thus each register changes at most 66 times, even on irreducible CFGs.
inline std::unordered_map<Reg,Congruence> strides(const Function& f) {
    struct Use { Reg result; U step; };
    std::unordered_map<Reg,std::vector<Use>> uses;
    std::unordered_map<Reg,Congruence> facts;
    std::vector<Reg> pending;
    auto merge=[&](Reg r,Congruence value) {
        auto [it,inserted]=facts.emplace(r,value);
        if (!inserted) {
            value=it->second.join(value);
            if (value==it->second) return;
            it->second=value;
        }
        pending.push_back(r);
    };
    for (const auto& p:f.parameters) if (u64(p.type)) merge(p.id,{});
    std::unordered_map<Reg,U> literals;
    for (const auto& b:f.blocks) {
        literals.clear();
        for (const auto& inst:b.instructions) {
            if (!u64(inst.result.type)) continue;
            const auto id=inst.result.id;
            if (inst.op==Op::Constant) {
                const auto value=inst.literal->bits.getZExtValue();
                literals.emplace(id,value);
                merge(id,{value,0});
            } else if (inst.op==Op::Add && inst.result.type.overflow==OverflowPolicy::Checked) {
                const auto& args=inst.operands;
                const auto side=literals.contains(args[1])?1:0;
                if (auto step=literals.find(args[side]);step!=literals.end())
                    uses[args[1-side]].push_back({id,step->second});
                else merge(id,{});
            } else merge(id,{});
        }
        for (const auto& e:b.exit.edges) {
            const auto& params=f.blocks[e.target].parameters;
            for (std::size_t i=0;i<params.size();++i)
                if (u64(params[i].type)) uses[e.arguments[i]].push_back({params[i].id,0});
        }
    }
    while (!pending.empty()) {
        const auto r=pending.back();
        pending.pop_back();
        auto it=uses.find(r);
        if (it==uses.end()) continue;
        const auto input=facts.at(r);
        for (auto use:it->second) merge(use.result,input.plus(use.step));
    }
    return facts;
}
}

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
    using array_bounds::u64;
    const auto strides=array_bounds::strides(f);
    auto bound=[&](Reg r) -> U {
        auto it=upper.find(r);
        const U hi=it==upper.end()?UINT64_MAX:it->second;
        auto stride=strides.find(r);
        return stride==strides.end()?hi:stride->second.tighten(hi);
    };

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
