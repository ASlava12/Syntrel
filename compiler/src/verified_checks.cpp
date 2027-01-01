#include "verified_checks.hpp"
#include "array_bounds.hpp"

namespace lang::detail {
namespace {
using U=std::uint64_t;
struct Bound {
    U high{UINT64_MAX};
    const Instruction* first{};
    const Instruction* second{};
    bool more{};
    bool operator==(const Bound&) const = default;
    void include(const Instruction* p) {
        if (!p || p==first || p==second) return;
        if (!first) first=p;
        else if (!second) second=p;
        else more=true;
    }
    void include(Bound other) {
        include(other.first);
        include(other.second);
        more|=other.more;
    }
};
bool small_unsigned(const Type& t) {return t.kind==TypeKind::Unsigned && t.bits<=64;}
U maximum(const Type& t) {
    return small_unsigned(t) && t.bits<64?(U{1}<<t.bits)-1:UINT64_MAX;
}
using Facts=std::unordered_map<Reg,Bound>;
struct Incoming {
    Facts facts;
    unsigned visits{};
    bool queued{};

    // Missing facts represent the full type. A join can only weaken a cap.
    bool merge(Facts next,bool backedge) {
        if (!queued && !visits) {
            facts=std::move(next);
            return true;
        }
        bool changed=false;
        for (auto it=facts.begin();it!=facts.end();) {
            auto other=next.find(it->first);
            // Widen a growing loop counter at the header. The comparison
            // can still narrow it on the next edge into the loop body.
            if (other==next.end() || (backedge && visits && other->second.high>it->second.high)) {
                it=facts.erase(it);
                changed=true;
                continue;
            }
            auto joined=it->second;
            joined.high=std::max(joined.high,other->second.high);
            joined.include(other->second);
            changed|=joined!=it->second;
            it->second=joined;
            ++it;
        }
        return changed;
    }
};
void explain(CheckExplanation& item,Bound x) {
    for (auto p:{x.first,x.second}) if (p)
        (p->op==Op::Require?item.contracts:item.branches).push_back(p->span);
    if (x.more) item.reason+=" (additional guards)";
}

}

std::unordered_set<Reg> verify_native_checks(const Function& f,std::vector<CheckExplanation>* report) {
    std::unordered_set<Reg> safe;
    bool indices=false,numeric=false;
    for (const auto& b:f.blocks) for (const auto& i:b.instructions) {
        indices|=i.op==Op::Index || i.op==Op::CheckIndex || i.op==Op::ReplaceIndex;
        numeric|=small_unsigned(i.result.type) &&
            (i.op==Op::Add || i.op==Op::Mul || i.op==Op::Shl || i.op==Op::Shr);
    }
    if (!indices && !numeric) return safe;
    if (indices) safe=proven_array_indices(f);
    std::unordered_map<Reg,const Type*> types;
    std::unordered_set<Reg> globals;
    for (const auto& p:f.parameters) {
        types.emplace(p.id,&p.type);
        if (small_unsigned(p.type)) globals.insert(p.id);
    }
    std::vector<Incoming> inputs(f.blocks.size());
    std::deque<BlockId> pending;
    auto visit=[&](BlockId n,bool final) {
        const auto& b=f.blocks[n];
        auto bounds=inputs[n].facts;
        std::unordered_map<Reg,const Instruction*> defs;
        for (const auto& p:b.parameters) types.emplace(p.id,&p.type);
        auto bound=[&](Reg r)->Bound {
            if (auto it=bounds.find(r);it!=bounds.end()) return it->second;
            return {maximum(*types.at(r))};
        };
        // Orient the comparison to x < y or x <= y on this particular edge.
        auto refine=[&](Reg test,bool yes,const Instruction* contract)
                ->std::optional<std::pair<Reg,Bound>> {
            if (!defs.contains(test)) return {};
            const auto& cmp=*defs.at(test);
            if (!is_ordering(cmp.op) || cmp.operands.size()!=2) return {};
            const bool reverse=cmp.op==Op::Greater || cmp.op==Op::GreaterEqual;
            const bool strict=cmp.op==Op::Less || cmp.op==Op::Greater;
            const unsigned side=reverse^(!yes);
            const auto x=cmp.operands[side],y=cmp.operands[1-side];
            if (!small_unsigned(*types.at(x))) return {};
            auto cap=bound(y);
            if (strict==yes) {
                if (!cap.high) return {};
                --cap.high;
            }
            if (cap.high>=bound(x).high) return {};
            cap.include(contract?contract:&cmp);
            return std::pair{x,cap};
        };
        for (const auto& i:b.instructions) {
            const auto id=i.result.id;
            const auto& a=i.operands;
            const auto& t=i.result.type;
            types.emplace(id,&t);
            defs.emplace(id,&i);
            if (i.op==Op::Constant && small_unsigned(t)) {
                bounds[id]={i.literal->bits.getZExtValue()};
            } else if (i.op==Op::Require) {
                if (auto fact=refine(a[0],true,&i)) bounds[fact->first]=fact->second;
            } else if (i.op==Op::ConvertExact && small_unsigned(t) && small_unsigned(*types.at(a[0]))) {
                const auto source=bound(a[0]);
                if (source.high<bound(id).high) bounds[id]=source;
            } else if (i.op==Op::Index || i.op==Op::CheckIndex || i.op==Op::ReplaceIndex) {
                if (!final) continue;
                const auto& array=*types.at(a[0]);
                if (!array.is_array() || array.indirect_array() || !array_bounds::u64(*types.at(a[1]))) continue;
                const auto x=bound(a[1]);
                if (x.high<array.extent) safe.insert(id);
                if (report) {
                    const bool removed=safe.contains(id);
                    const bool flow=removed && x.high>=array.extent;
                    report->push_back({i.span,"array index",flow?"verified control-flow bound":
                        "upper "+std::to_string(x.high)+(removed?" < ":" >= ")+std::to_string(array.extent),removed,{},{}});
                    if (!flow) explain(report->back(),x);
                }
            } else if (small_unsigned(t) && t.overflow==OverflowPolicy::Checked &&
                       (i.op==Op::Add || i.op==Op::Mul || i.op==Op::Shl || i.op==Op::Shr)) {
                if ((i.op==Op::Shl || i.op==Op::Shr) && !small_unsigned(*types.at(a[1]))) {
                    if (final && report) report->push_back({i.span,i.op==Op::Shl?"left shift":"right shift",
                        "count is not an unsigned integer of at most 64 bits",false,{},{}});
                    continue;
                }
                auto x=bound(a[0]);
                const auto y=bound(a[1]);
                bool ok=false;
                const char* kind;
                const auto before=x.high,limit=maximum(t);
                if (i.op==Op::Add) {
                    kind="addition overflow";
                    ok=x.high<=limit-y.high;
                    if (ok) x.high+=y.high;
                } else if (i.op==Op::Mul) {
                    kind="multiplication overflow";
                    ok=!y.high || x.high<=limit/y.high;
                    if (ok) x.high*=y.high;
                } else {
                    kind=i.op==Op::Shl?"left shift":"right shift";
                    ok=y.high<t.bits;
                    if (i.op==Op::Shl) {
                        ok=ok && x.high<=(limit>>y.high);
                        if (ok) x.high<<=y.high;
                    }
                }
                x.include(y);
                if (ok) {
                    if (final) safe.insert(id);
                    bounds[id]=x;
                }
                if (final && report) {
                    std::string reason="operand upper bounds "+std::to_string(before)+", "+std::to_string(y.high);
                    if (ok) reason+=", result <= "+std::to_string(x.high);
                    else if (i.op==Op::Shl || i.op==Op::Shr)
                        reason+=y.high>=t.bits?", count not proven below "+std::to_string(t.bits):", shifted value may overflow "+t.str();
                    else reason+=", result may overflow "+t.str();
                    report->push_back({i.span,kind,std::move(reason),ok,{},{}});
                    explain(report->back(),x);
                }
            }
        }
        if (final) return;
        for (std::size_t k=0;k<b.exit.edges.size();++k) {
            const auto& edge=b.exit.edges[k];
            const auto& params=f.blocks[edge.target].parameters;
            const auto refined=b.exit.kind==ExitKind::Branch?refine(*b.exit.value,k==0,nullptr):std::nullopt;
            Facts next;
            // Keep storage linear in the graph even with many global parameters.
            // Dropping an assumption only restores a runtime guard.
            for (const auto& [r,x]:bounds) {
                if (!globals.contains(r)) continue;
                if (next.size()==64) {next.clear();break;}
                next.emplace(r,x);
            }
            if (refined && globals.contains(refined->first)) next[refined->first]=refined->second;
            for (std::size_t j=0;j<params.size();++j) {
                const auto& param=params[j];
                if (!small_unsigned(param.type)) continue;
                const auto r=edge.arguments[j];
                const auto value=refined && refined->first==r?refined->second:bound(r);
                if (value.high<maximum(param.type)) next.emplace(param.id,value);
            }
            auto& target=inputs[edge.target];
            if (target.merge(std::move(next),edge.target<=n) && !target.queued) {
                target.queued=true;
                pending.push_back(edge.target);
            }
        }
    };
    if (f.blocks.size()>1) {
        pending.push_back(0);
        while (!pending.empty()) {
            auto n=pending.front();
            pending.pop_front();
            auto& input=inputs[n];
            input.queued=false;
            // Widen growing cycles and staggered joins to the complete domain.
            if (++input.visits==8) input.facts.clear();
            visit(n,false);
        }
    }
    // Never expose tentative results from before a later predecessor arrived.
    for (BlockId n=0;n<f.blocks.size();++n) visit(n,true);
    return safe;
}
}
