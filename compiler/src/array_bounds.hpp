#pragma once
#include "lang/mir.hpp"
#include <algorithm>
#include <deque>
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
inline std::unordered_map<Reg,Congruence> strides(const Function& f, const auto* inputs) {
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
    for (const auto& p:f.parameters) if (u64(p.type))
        merge(p.id,inputs && inputs->contains(p.id)?inputs->at(p.id).stride:Congruence{});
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
            } else if (inst.op==Op::Call && inputs && inputs->contains(id)) {
                merge(id,inputs->at(id).stride);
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

// Facts for other analyses over the same immutable MIR. A branch can
// have two edges to the same block with different arguments.
struct IndexFlow {
    std::unordered_map<Reg,std::uint64_t> upper;
    std::vector<std::uint8_t> edges;
    bool possible(BlockId from,std::size_t edge) const {
        return edges[from] & (1u<<edge);
    }
};

// Optional facts for selecting callback slots. A set bit in required
// is always one, a clear bit in allowed is always zero.
struct IndexDomain {
    using U=std::uint64_t;
    U high{UINT64_MAX};
    array_bounds::Congruence stride{};
    U required{},allowed{UINT64_MAX};

    bool operator==(const IndexDomain&) const = default;
    IndexDomain join(const IndexDomain& d) const {
        return {std::max(high,d.high),stride.join(d.stride),required&d.required,allowed|d.allowed};
    }

    bool includes(U slot,bool grouped) const {
        if (slot>high || slot>allowed) return false;
        // A grouped slot stands for every index from slot to the end.
        // Its first index alone cannot disprove membership.
        if (grouped) return true;
        if ((slot&required)!=required || (slot&allowed)!=slot) return false;
        return stride.modulus?slot%stride.modulus==stride.residue:slot==stride.residue;
    }
    bool exact() const { return !stride.modulus || required==allowed || required==high; }
};
using IndexDomains=std::unordered_map<Reg,IndexDomain>;

// Join inclusive upper bounds at block parameters. An unchanged value
// forwarded around a nested loop keeps the bound from its outer guard.
// All edges participate, including parallel edges and loop backedges.
inline std::unordered_set<Reg> proven_array_indices(
        const Function& f,IndexFlow* flow=nullptr,IndexDomains* domains=nullptr,
        const IndexDomains* inputs=nullptr) {
    if (domains) {
        domains->clear();
        if (inputs) *domains=*inputs;
    }
    if (flow) {
        flow->upper.clear();
        flow->edges.assign(f.blocks.size(),0);
    }
    using U=std::uint64_t;
    struct Bits {
        // Identity for the first reachable edge. A bit is required on
        // every path or allowed on at least one path.
        U required{UINT64_MAX},allowed{};
        bool merge(const IndexDomain& d) {
            const U next_required=required&d.required;
            const U next_allowed=allowed|d.allowed;
            if (next_required==required && next_allowed==allowed) return false;
            required=next_required;
            allowed=next_allowed;
            return true;
        }
    };
    struct Incoming {
        std::vector<U> upper;
        std::vector<Bits> bits;
        unsigned visits{};
        bool queued{};
    };
    std::vector<Incoming> incoming(f.blocks.size());
    std::unordered_map<Reg,const Type*> types;
    for (const auto& p:f.parameters) types.emplace(p.id,&p.type);
    std::unordered_set<Reg> proven;
    std::unordered_map<Reg,U> upper;
    std::unordered_map<Reg,U> constants;
    using array_bounds::u64;
    const auto strides=array_bounds::strides(f,inputs);
    auto bound=[&](Reg r) -> U {
        auto it=upper.find(r);
        const U hi=it==upper.end()?UINT64_MAX:it->second;
        auto stride=strides.find(r);
        return stride==strides.end()?hi:stride->second.tighten(hi);
    };

    auto domain=[&](Reg r) {
        IndexDomain value;
        value.high=bound(r);
        if (auto it=strides.find(r);it!=strides.end()) value.stride=it->second;
        return value;
    };
    auto lookup=[&](Reg r) {
        auto it=domains->find(r);
        return it==domains->end()?IndexDomain{}:it->second;
    };

    std::deque<BlockId> pending{0};
    incoming[0].queued=true;
    while (!pending.empty()) {
        const auto n=pending.front();
        pending.pop_front();
        upper.clear();
        if (n==0 && inputs)
            for (const auto& p:f.parameters)
                if (auto it=inputs->find(p.id);it!=inputs->end()) upper.emplace(p.id,it->second.high);
        constants.clear();
        const auto& b=f.blocks[n];
        auto& in=incoming[n];
        in.queued=false;
        // Bound compile time even for graphs with many staggered joins.
        // On the last visit use the entire domain, then propagate it.
        if (++in.visits==8) {
            std::fill(in.upper.begin(),in.upper.end(),UINT64_MAX);
            std::fill(in.bits.begin(),in.bits.end(),Bits{0,UINT64_MAX});
        }
        for (std::size_t i=0;i<b.parameters.size();++i) {
            const auto& p=b.parameters[i];
            types.emplace(p.id,&p.type);
            if (u64(p.type)) {
                upper.emplace(p.id,in.upper[i]);
                // Replace provisional bounds on every revisit, including widening.
                if (flow) flow->upper[p.id]=bound(p.id);
                if (domains) {
                    auto value=domain(p.id);
                    value.required=in.bits[i].required;
                    value.allowed=in.bits[i].allowed;
                    value.high=std::min(value.high,value.allowed);
                    upper[p.id]=value.high;
                    (*domains)[p.id]=value;
                }
            }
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
                    // A later predecessor can invalidate a provisional proof.
                    // Only the final set is exposed to code generation.
                    if (hi<a.extent) proven.insert(id);
                    else proven.erase(id);
                    // The checked result is available only on success.
                    if (inst.op==Op::CheckIndex && a.extent)
                        upper.emplace(id,std::min<U>(hi,a.extent-1));
                }
            }
            if (!u64(inst.result.type)) {
                if (domains && inst.op==Op::Constant && inst.result.type.is_integer()) {
                    const auto& bits=inst.literal->bits;
                    if ((!inst.result.type.is_signed() || !bits.isNegative()) && bits.getActiveBits()<=64) {
                        const U v=bits.getZExtValue();
                        (*domains)[id]={v,{v,0},v,v};
                    }
                }
                continue;
            }
            if (inst.op==Op::Call && inputs && inputs->contains(id)) {
                // Supplied domains for direct results are valid only on
                // the continuation where the call succeeded.
                upper.emplace(id,inputs->at(id).high);
                continue;
            }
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
            if (domains) {
                auto value=domain(id);
                if (inst.op==Op::CheckIndex) {
                    const auto input=lookup(args[1]);
                    value=input;
                    value.high=std::min(input.high,bound(id));
                } else if (inst.op==Op::BitNot) {
                    const auto x=lookup(args[0]);
                    value.required=~x.allowed;
                    value.allowed=~x.required;
                    upper[id]=value.high=value.allowed;
                } else if (inst.op==Op::Shr || (inst.op==Op::Shl &&
                           (inst.result.type.overflow==OverflowPolicy::Checked ||
                            inst.result.type.overflow==OverflowPolicy::Wrapping))) {
                    const auto count=lookup(args[1]);
                    if (count.required==count.allowed) {
                        const auto x=lookup(args[0]);
                        auto shift=[&](U bits)->U {
                            if (count.required>=64) return 0;
                            return inst.op==Op::Shr?bits>>count.required:bits<<count.required;
                        };
                        value.required=shift(x.required);
                        value.allowed=shift(x.allowed);
                        upper[id]=value.high=value.allowed;
                    }
                } else if (inst.op==Op::BitAnd || inst.op==Op::BitOr || inst.op==Op::BitXor) {
                    const auto x=lookup(args[0]),y=lookup(args[1]);
                    if (inst.op==Op::BitAnd) {
                        value.required=x.required&y.required;
                        value.allowed=x.allowed&y.allowed;
                        value.high=std::min({x.high,y.high,value.allowed});
                    } else if (inst.op==Op::BitXor) {
                        value.required=(x.required&~y.allowed)|(y.required&~x.allowed);
                        value.allowed=(x.allowed&~y.required)|(y.allowed&~x.required);
                        value.high=value.allowed;
                    } else {
                        value.required=x.required|y.required;
                        value.allowed=x.allowed|y.allowed;
                        value.high=value.allowed;
                    }
                    // Also carry the cap through subsequent arithmetic.
                    upper[id]=value.high;
                } else if (auto c=constants.find(id);c!=constants.end())
                    value.required=value.allowed=c->second;
                (*domains)[id]=value;
            }
        }
        for (std::size_t k=0;k<b.exit.edges.size();++k) {
            const auto& e=b.exit.edges[k];
            auto& target=incoming[e.target];
            bool changed=!target.visits && !target.queued;
            if (changed) {
                target.upper.resize(e.arguments.size());
                if (domains) target.bits.resize(e.arguments.size());
            }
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
                    // No unsigned index is below zero. If the limit
                    // grows, this block is revisited and the edge reopens.
                    if (!limit) continue;
                    cap=limit-1;
                } else cap=limit;
                // The smaller operand cannot be a constant above the cap
                // (e.g. UINT64_MAX < x). Widening can reopen this edge too.
                if (auto c=constants.find(*refined);c!=constants.end() && c->second>cap) continue;
            }
            // Record an edge only after refinement. Later widening can
            // reopen a previously impossible edge, never retract one.
            if (flow) flow->edges[n]|=1u<<k;
            // Merge parallel edges independently, even at the same target.
            for (std::size_t i=0;i<e.arguments.size();++i) {
                const auto r=e.arguments[i];
                auto hi=bound(r);
                if (refined==r) hi=std::min(hi,cap);
                // A new edge can admit a previously impossible slot even
                // if its numeric upper bound does not increase.
                if (domains && target.bits[i].merge(lookup(r))) changed=true;
                if (hi<=target.upper[i]) continue;
                // Widen a growing loop parameter immediately. The next
                // comparison can still narrow it on the guarded edge.
                target.upper[i]=e.target<=n && target.visits?UINT64_MAX:hi;
                changed=true;
            }
            if (changed && !target.queued) {
                target.queued=true;
                pending.push_back(e.target);
            }
        }
    }
    return proven;
}
}
