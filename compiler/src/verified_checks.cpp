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
}

std::unordered_set<Reg> verify_native_checks(const Function& f,std::vector<CheckExplanation>* report) {
    std::unordered_set<Reg> safe;
    bool indices=false,numeric=false;
    for (const auto& b:f.blocks) for (const auto& i:b.instructions) {
        indices|=i.op==Op::Index || i.op==Op::CheckIndex || i.op==Op::ReplaceIndex;
        numeric|=array_bounds::u64(i.result.type) &&
            (i.op==Op::Add || i.op==Op::Mul || i.op==Op::Shl || i.op==Op::Shr);
    }
    if (!indices && !numeric) return safe;
    if (indices) safe=proven_array_indices(f);
    std::unordered_map<Reg,const Type*> types;
    for (const auto& p:f.parameters) types.emplace(p.id,&p.type);
    for (const auto& b:f.blocks) {
        // Only preceding successful guards on these exact SSA values apply.
        // Never carry local assumptions onto a different branch or loop visit.
        std::unordered_map<Reg,Bound> bounds;
        std::unordered_map<Reg,const Instruction*> defs;
        for (const auto& p:b.parameters) types.emplace(p.id,&p.type);
        auto bound=[&](Reg r)->Bound {
            if (auto it=bounds.find(r);it!=bounds.end()) return it->second;
            const auto& t=*types.at(r);
            if (small_unsigned(t) && t.bits<64) return {(U{1}<<t.bits)-1};
            return {};
        };
        for (const auto& i:b.instructions) {
            const auto id=i.result.id;
            const auto& a=i.operands;
            const auto& t=i.result.type;
            types.emplace(id,&t);
            defs.emplace(id,&i);
            if (i.op==Op::Constant && small_unsigned(t)) {
                bounds[id]={i.literal->bits.getZExtValue()};
            } else if (i.op==Op::Require && defs.contains(a[0])) {
                const auto& cmp=*defs.at(a[0]);
                if (!is_ordering(cmp.op) || cmp.operands.size()!=2) continue;
                const bool reverse=cmp.op==Op::Greater || cmp.op==Op::GreaterEqual;
                const auto x=cmp.operands[reverse],y=cmp.operands[!reverse];
                if (!small_unsigned(*types.at(x)) || !defs.contains(y) || defs.at(y)->op!=Op::Constant) continue;
                U cap=defs.at(y)->literal->bits.getZExtValue();
                if (cmp.op==Op::Less || cmp.op==Op::Greater) {
                    if (!cap) continue;
                    --cap;
                }
                if (cap<bound(x).high) bounds[x]={cap,&i};
            } else if (i.op==Op::ConvertExact && small_unsigned(t) && small_unsigned(*types.at(a[0]))) {
                const auto source=bound(a[0]);
                if (source.high<bound(id).high) bounds[id]=source;
            } else if (i.op==Op::Index || i.op==Op::CheckIndex || i.op==Op::ReplaceIndex) {
                const auto& array=*types.at(a[0]);
                if (!array.is_array() || array.indirect_array() || !array_bounds::u64(*types.at(a[1]))) continue;
                const auto x=bound(a[1]);
                if (x.high<array.extent) safe.insert(id);
                if (report) {
                    const bool removed=safe.contains(id);
                    const bool flow=removed && x.high>=array.extent;
                    report->push_back({i.span,"array index",flow?"verified control-flow bound":
                        "upper "+std::to_string(x.high)+(removed?" < ":" >= ")+std::to_string(array.extent),removed,{}});
                    if (!flow) for (auto p:{x.first,x.second}) if (p) report->back().contracts.push_back(p->span);
                }
            } else if (array_bounds::u64(t) && t.overflow==OverflowPolicy::Checked &&
                       (i.op==Op::Add || i.op==Op::Mul || i.op==Op::Shl || i.op==Op::Shr)) {
                if ((i.op==Op::Shl || i.op==Op::Shr) && !small_unsigned(*types.at(a[1]))) {
                    if (report) report->push_back({i.span,i.op==Op::Shl?"left shift":"right shift",
                        "count is not an unsigned integer of at most 64 bits",false,{}});
                    continue;
                }
                auto x=bound(a[0]);
                const auto y=bound(a[1]);
                bool ok=false;
                const char* kind;
                const auto before=x.high;
                if (i.op==Op::Add) {
                    kind="addition overflow";
                    ok=x.high<=UINT64_MAX-y.high;
                    if (ok) x.high+=y.high;
                } else if (i.op==Op::Mul) {
                    kind="multiplication overflow";
                    ok=!y.high || x.high<=UINT64_MAX/y.high;
                    if (ok) x.high*=y.high;
                } else {
                    kind=i.op==Op::Shl?"left shift":"right shift";
                    ok=y.high<64;
                    if (i.op==Op::Shl) {
                        ok=ok && x.high<=(UINT64_MAX>>y.high);
                        if (ok) x.high<<=y.high;
                    }
                }
                x.include(y);
                if (ok) {
                    safe.insert(id);
                    bounds[id]=x;
                }
                if (report) {
                    std::string reason="operand upper bounds "+std::to_string(before)+", "+std::to_string(y.high);
                    if (ok) reason+=", result <= "+std::to_string(x.high);
                    else if (i.op==Op::Shl || i.op==Op::Shr)
                        reason+=y.high>=64?", count not proven below 64":", shifted value may overflow UInt[64]";
                    else reason+=", result may overflow UInt[64]";
                    if (x.more) reason+=" (additional contracts)";
                    report->push_back({i.span,kind,std::move(reason),ok,{}});
                    for (auto p:{x.first,x.second}) if (p) report->back().contracts.push_back(p->span);
                }
            }
        }
    }
    return safe;
}
}
