#include "verified_checks.hpp"
#include "array_bounds.hpp"
#include <llvm/ADT/SmallString.h>
#include <array>
#include <map>

namespace lang::detail {
namespace {
// Exact signed intermediates, even for (2^64-1)^2. Never narrow a
// candidate result to the program type before checking both endpoints.
using Wide=llvm::APInt;
constexpr unsigned width=129;
bool supported(const Type& t) {return t.is_fixed_integer() && t.bits<=64;}
Wide extend(const Wide& x,const Type& t) {
    return t.is_signed()?x.sext(width):x.zext(width);
}
std::string decimal(const Wide& x) {
    llvm::SmallString<48> text;
    x.toString(text,10,true);
    return std::string(text);
}
struct Bound {
    Wide low,high;
    // Two endpoints per operand. Report extra contributors compactly.
    std::array<const Instruction*,4> origins{};
    bool more{};
    bool operator==(const Bound&) const = default;
    void include(const Instruction* p) {
        if (!p) return;
        for (auto& site:origins) {
            if (site==p) return;
            if (!site) {site=p;return;}
        }
        more=true;
    }
    void include(const Bound& other) {
        for (auto p:other.origins) include(p);
        more|=other.more;
    }
};
Bound domain(const Type& t) {
    if (t.is_signed())
        return {Wide::getSignedMinValue(t.bits).sext(width),Wide::getSignedMaxValue(t.bits).sext(width)};
    return {Wide(width,0),Wide::getMaxValue(t.bits).zext(width)};
}
bool tighter(const Bound& x,const Bound& outer) {
    return x.low.sgt(outer.low) || x.high.slt(outer.high);
}
std::string interval(const Bound& x) {
    return "["+decimal(x.low)+", "+decimal(x.high)+"]";
}
bool arithmetic(Op op) {
    return op==Op::Add || op==Op::Sub || op==Op::Mul || op==Op::Neg || op==Op::Shl || op==Op::Shr;
}
// Products and shifts can attain either extreme at a different corner
// depending on the signs. The shift counts have already been checked.
Bound evaluate(Op op,const Bound& x,const Bound& y) {
    if (op==Op::Add) return {x.low+y.low,x.high+y.high};
    if (op==Op::Sub) return {x.low-y.high,x.high-y.low};
    if (op==Op::Neg) return {-x.high,-x.low};
    auto corner=[&](const Wide& a,const Wide& b) {
        if (op==Op::Mul) return a*b;
        const auto count=static_cast<unsigned>(b.getZExtValue());
        return op==Op::Shl?a.shl(count):a.ashr(count);
    };
    const auto first=corner(x.low,y.low);
    Bound result{first,first};
    for (const auto& value:{corner(x.low,y.high),corner(x.high,y.low),corner(x.high,y.high)}) {
        if (value.slt(result.low)) result.low=value;
        if (value.sgt(result.high)) result.high=value;
    }
    return result;
}
const char* description(Op op) {
    switch (op) {
    case Op::Add: return "addition overflow";
    case Op::Sub: return "subtraction overflow";
    case Op::Neg: return "negation overflow";
    case Op::Mul: return "multiplication overflow";
    case Op::Shl: return "left shift";
    default: return "right shift";
    }
}
using Facts=std::unordered_map<Reg,Bound>;
// Key (a,b) witnesses a <= b. A proof belongs to the actual operands,
// not to the source variable names which may be reassigned in a loop.
using Orders=std::map<std::pair<Reg,Reg>,const Instruction*>;
struct Incoming {
    Facts facts;
    Orders orders;
    unsigned visits{};
    bool queued{};

    // Missing facts represent the full type. A join can only widen a range.
    bool merge(Facts next,Orders incoming,bool backedge) {
        if (!queued && !visits) {
            facts=std::move(next);
            orders=std::move(incoming);
            return true;
        }
        bool changed=std::erase_if(orders,[&](const auto& pair) {
            auto found=incoming.find(pair.first);
            return found==incoming.end() || found->second!=pair.second;
        })!=0;
        for (auto it=facts.begin();it!=facts.end();) {
            auto other=next.find(it->first);
            // Widen a growing loop counter at the header. The comparison
            // can still narrow it on the next edge into the loop body.
            if (other==next.end() || (backedge && visits && tighter(it->second,other->second))) {
                it=facts.erase(it);
                changed=true;
                continue;
            }
            auto joined=it->second;
            if (other->second.high.sgt(joined.high)) joined.high=other->second.high;
            if (other->second.low.slt(joined.low)) joined.low=other->second.low;
            joined.include(other->second);
            changed|=joined!=it->second;
            it->second=joined;
            ++it;
        }
        return changed;
    }
};
void explain(CheckExplanation& item,Bound x) {
    for (auto p:x.origins) if (p)
        (p->op==Op::Require?item.contracts:item.branches).push_back(p->span);
    if (x.more) item.reason+=" (additional guards)";
}

}

std::unordered_set<Reg> verify_native_checks(const Function& f,std::vector<CheckExplanation>* report) {
    std::unordered_set<Reg> safe;
    bool indices=false,numeric=false,subtract=false;
    for (const auto& b:f.blocks) for (const auto& i:b.instructions) {
        indices|=i.op==Op::Index || i.op==Op::CheckIndex || i.op==Op::ReplaceIndex;
        subtract|=i.op==Op::Sub && supported(i.result.type);
        numeric|=supported(i.result.type) && arithmetic(i.op);
    }
    if (!indices && !numeric) return safe;
    if (indices) safe=proven_array_indices(f);
    std::unordered_map<Reg,const Type*> types;
    std::unordered_set<Reg> globals;
    for (const auto& p:f.parameters) {
        types.emplace(p.id,&p.type);
        if (supported(p.type)) globals.insert(p.id);
    }
    std::vector<Incoming> inputs(f.blocks.size());
    std::deque<BlockId> pending;
    auto visit=[&](BlockId n,bool final) {
        const auto& b=f.blocks[n];
        auto bounds=inputs[n].facts;
        auto orders=inputs[n].orders;
        std::unordered_map<Reg,const Instruction*> defs;
        for (const auto& p:b.parameters) types.emplace(p.id,&p.type);
        auto bound=[&](Reg r)->Bound {
            if (auto it=bounds.find(r);it!=bounds.end()) return it->second;
            return domain(*types.at(r));
        };
        // Orient the comparison to x < y or x <= y on this particular edge.
        auto refine=[&](Reg test,bool yes,const Instruction* contract,Orders& relations)->Facts {
            Facts result;
            if (!defs.contains(test)) return result;
            const auto& cmp=*defs.at(test);
            if (!is_ordering(cmp.op) || cmp.operands.size()!=2) return result;
            const bool reverse=cmp.op==Op::Greater || cmp.op==Op::GreaterEqual;
            const bool strict=cmp.op==Op::Less || cmp.op==Op::Greater;
            const unsigned side=reverse^(!yes);
            const auto x=cmp.operands[side],y=cmp.operands[1-side];
            if (x==y || !supported(*types.at(x))) return result;
            const auto left=bound(x),right=bound(y);
            const Wide delta(width,strict==yes);
            const auto upper=right.high-delta,lower=left.low+delta;
            if (upper.slt(left.low)) return result; // contradictory edge
            const auto* site=contract?contract:&cmp;
            if (subtract && left.low!=left.high && right.low!=right.high)
                relations[{x,y}]=site;
            if (upper.slt(left.high)) {
                auto value=left;
                value.high=upper;
                value.include(site);
                value.include(right);
                result.emplace(x,std::move(value));
            }
            if (lower.sgt(right.low)) {
                auto value=right;
                value.low=lower;
                value.include(site);
                value.include(left);
                result.emplace(y,std::move(value));
            }
            return result;
        };
        for (const auto& i:b.instructions) {
            const auto id=i.result.id;
            const auto& a=i.operands;
            const auto& t=i.result.type;
            types.emplace(id,&t);
            defs.emplace(id,&i);
            if (i.op==Op::Constant && supported(t)) {
                auto value=extend(i.literal->bits,t);
                bounds[id]={value,value};
            } else if (i.op==Op::Require) {
                for (auto& [r,value]:refine(a[0],true,&i,orders)) bounds[r]=std::move(value);
            } else if (i.op==Op::ConvertExact && supported(t) && supported(*types.at(a[0]))) {
                auto source=bound(a[0]);
                const auto target=domain(t);
                if (source.low.slt(target.low)) source.low=target.low;
                if (source.high.sgt(target.high)) source.high=target.high;
                if (source.low.sle(source.high) && tighter(source,target)) bounds[id]=std::move(source);
            } else if (i.op==Op::Index || i.op==Op::CheckIndex || i.op==Op::ReplaceIndex) {
                if (!final) continue;
                const auto& array=*types.at(a[0]);
                if (!array.is_array() || array.indirect_array() || !array_bounds::u64(*types.at(a[1]))) continue;
                const auto x=bound(a[1]);
                if (x.high.ult(array.extent)) safe.insert(id);
                if (report) {
                    const bool removed=safe.contains(id);
                    const bool flow=removed && x.high.uge(array.extent);
                    report->push_back({i.span,"array index",flow?"verified control-flow bound":
                        "upper "+decimal(x.high)+(removed?" < ":" >= ")+std::to_string(array.extent),removed,{},{}});
                    if (!flow) explain(report->back(),x);
                }
            } else if (supported(t) && t.overflow==OverflowPolicy::Checked && arithmetic(i.op)) {
                const bool shift=i.op==Op::Shl || i.op==Op::Shr;
                if (shift && !supported(*types.at(a[1]))) {
                    if (final && report) report->push_back({i.span,description(i.op),
                        "count is not a fixed integer of at most 64 bits",false,{},{}});
                    continue;
                }
                const auto x=bound(a[0]);
                const auto y=i.op==Op::Neg?x:bound(a[1]);
                const auto limits=domain(t);
                const bool count_ok=!shift || (!y.low.isNegative() && y.high.ult(t.bits));
                auto result=count_ok?evaluate(i.op,x,y):limits;
                result.include(x);
                result.include(y);
                bool ordered=false;
                if (i.op==Op::Sub) {
                    const auto witness=orders.find({a[1],a[0]});
                    if (a[0]==a[1]) {
                        result.low=result.high=Wide(width,0);
                        ordered=true;
                    } else if (result.low.isNegative() && witness!=orders.end()) {
                        result.low=Wide(width,0);
                        result.include(witness->second);
                        ordered=true;
                    }
                }
                const bool ok=count_ok && result.low.sle(result.high) &&
                              result.low.sge(limits.low) && result.high.sle(limits.high);
                if (ok) {
                    if (final) safe.insert(id);
                    bounds[id]=result;
                }
                if (final && report) {
                    std::string reason;
                    if (i.op==Op::Neg) reason="operand "+interval(x);
                    else if (t.is_signed() || i.op==Op::Sub || y.low.isNegative())
                        reason="operands "+interval(x)+", "+interval(y);
                    else reason="operand upper bounds "+decimal(x.high)+", "+decimal(y.high);
                    if (ordered) reason+=", left >= right";
                    if (!count_ok) reason+=y.low.isNegative()?", count may be negative":
                                                ", count not proven below "+std::to_string(t.bits);
                    else {
                        reason+=", result "+interval(result);
                        if (!ok) reason+=" outside "+t.str();
                    }
                    report->push_back({i.span,description(i.op),std::move(reason),ok,{},{}});
                    explain(report->back(),result);
                }
            }
        }
        if (final) return;
        for (std::size_t k=0;k<b.exit.edges.size();++k) {
            const auto& edge=b.exit.edges[k];
            const auto& params=f.blocks[edge.target].parameters;
            auto relations=orders;
            const auto refined=b.exit.kind==ExitKind::Branch?refine(*b.exit.value,k==0,nullptr,relations):Facts{};
            std::unordered_map<Reg,Reg> forwarded;
            Facts next;
            // Keep storage linear in the graph even with many global parameters.
            // Dropping an assumption only restores a runtime guard.
            for (const auto& [r,x]:bounds) {
                if (!globals.contains(r)) continue;
                if (next.size()==64) {next.clear();break;}
                next.emplace(r,x);
            }
            for (const auto& [r,value]:refined) if (globals.contains(r)) next[r]=value;
            for (std::size_t j=0;j<params.size();++j) {
                const auto& param=params[j];
                if (!supported(param.type)) continue;
                const auto r=edge.arguments[j];
                if (!relations.empty()) forwarded.emplace(r,param.id);
                const auto value=refined.contains(r)?refined.at(r):bound(r);
                if (tighter(value,domain(param.type))) next.emplace(param.id,value);
            }
            Orders next_orders;
            auto rename=[&](Reg r)->std::optional<Reg> {
                if (auto pos=forwarded.find(r);pos!=forwarded.end()) return pos->second;
                if (globals.contains(r)) return r;
                return {};
            };
            for (const auto& [pair,site]:relations) {
                auto x=rename(pair.first),y=rename(pair.second);
                if (x && y) next_orders.emplace(std::pair{*x,*y},site);
                if (next_orders.size()==64) break;
            }
            auto& target=inputs[edge.target];
            if (target.merge(std::move(next),std::move(next_orders),edge.target<=n) && !target.queued) {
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
            if (++input.visits==8) {input.facts.clear();input.orders.clear();}
            visit(n,false);
        }
    }
    // Never expose tentative results from before a later predecessor arrived.
    for (BlockId n=0;n<f.blocks.size();++n) visit(n,true);
    return safe;
}
}
