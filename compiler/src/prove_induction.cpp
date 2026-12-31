#include "prove.hpp"
#include "lang/execution_limits.hpp"
#include "lang/sequence.hpp"
#include "iteration_site.hpp"
#include <llvm/Support/SaveAndRestore.h>
#include <algorithm>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <utility>

namespace lang {
namespace {
struct Unsupported {};
void need(bool condition) {
    if (!condition) throw Unsupported{};
}

// Exact sparse polynomials in the inputs and one fresh iteration variable.
// Twice each coefficient is stored so k*(k-1)/2 is representable. Neither
// rounding nor modular arithmetic is allowed in a certificate.
using Int=llvm::APInt;
using Monomial=std::vector<unsigned>;
using Poly=std::map<Monomial,Int>;
constexpr unsigned width=512;
Poly constant(const Int& n) {
    if (n.isZero()) return {};
    need(n.isSignedIntN(width-1));
    return {{{},n.sextOrTrunc(width).shl(1)}};
}
Poly number(int n) {return constant(Int(width,n,true));}
Poly variable(unsigned id) {return {{{id},Int(width,2)}};}
bool nonnegative_constant(const Poly& p) {
    return p.empty() || (p.size()==1 && p.begin()->first.empty() && !p.begin()->second.isNegative());
}

struct Ring {
    unsigned fuel=100000;
    void accumulate(Poly& p,const Monomial& key,const Int& x,bool subtract=false) {
        need(fuel && key.size()<=8);
        --fuel;
        auto it=p.try_emplace(key,width,0).first;
        bool overflow=false;
        auto& y=it->second;
        y=subtract?y.ssub_ov(x,overflow):y.sadd_ov(x,overflow);
        need(!overflow && p.size()<=128);
        if (y.isZero()) p.erase(it);
    }
    Poly add(Poly a,const Poly& b,bool subtract=false) {
        for (const auto& [key,v]:b) accumulate(a,key,v,subtract);
        return a;
    }
    Poly sub(Poly a,const Poly& b) {return add(std::move(a),b,true);}
    Poly half(Poly a) {
        for (auto& [key,v]:a) {
            need(!v[0]);
            v=v.ashr(1);
        }
        return a;
    }
    Poly mul(const Poly& a,const Poly& b) {
        Poly result;
        for (const auto& [ka,x]:a) for (const auto& [kb,y]:b) {
            Monomial key=ka;
            key.insert(key.end(),kb.begin(),kb.end());
            std::sort(key.begin(),key.end());
            bool overflow=false;
            auto product=x.smul_ov(y,overflow);
            need(!overflow);
            accumulate(result,key,product);
        }
        return half(std::move(result));
    }
};

Int floor_div(const Int& x,const Int& positive) {
    need(positive.isStrictlyPositive());
    auto q=x.sdiv(positive);
    if (x.isNegative() && !x.srem(positive).isZero()) --q;
    return q;
}

Int product(const Int& a,const Int& b) {
    bool overflow=false;
    auto out=a.smul_ov(b,overflow);
    need(!overflow);
    return out;
}

// A row means p >= 0. Positive combinations and integral rounding
// preserve every integer solution. A negative constant proves
// inconsistency. Surviving projection alone never proves feasibility.
class LinearSystem {
    using Rows=std::vector<Poly>;
    using Point=std::map<unsigned,Int>;
    Ring& ring;
    static Int coefficient(const Poly& p,unsigned id) {
        auto it=p.find({id});
        return it==p.end()?Int(width,0):it->second;
    }
    void charge() {
        need(ring.fuel);
        --ring.fuel;
    }
    // Evaluate the part of a row whose variables have already been
    // assigned. When reconstructing a coordinate only that one is absent.
    static Int value(const Poly& p,const Point& point) {
        Int result(width,0);
        for (const auto& [key,v]:p) {
            if (!key.empty() && !point.contains(key.front())) continue;
            bool overflow=false;
            result=result.sadd_ov(key.empty()?v:product(v,point.at(key.front())),overflow);
            need(!overflow);
        }
        return result;
    }
    static void normalize(Poly& row) {
        // If every variable coefficient is divisible by d, the variable
        // part divided by d is integral. Round the constant down, also
        // for negative values: 2*x - 1 >= 0 becomes x - 1 >= 0.
        Int d(width,0);
        for (const auto& [key,v]:row) if (!key.empty()) {
            if (v.isOne() || v.isAllOnes()) return;
            d=llvm::APIntOps::GreatestCommonDivisor(d,v.abs());
            if (d.isOne()) return;
        }
        if (d.isZero()) return;
        need(d.isStrictlyPositive());
        if (d.isPowerOf2()) {
            // Arithmetic shift rounds negative constants toward minus infinity.
            auto shift=d.logBase2();
            for (auto& [key,v]:row) v=v.ashr(shift);
        } else {
            for (auto& [key,v]:row) v=key.empty()?floor_div(v,d):v.sdiv(d);
        }
        if (auto c=row.find({});c!=row.end() && c->second.isZero()) row.erase(c);
    }
    struct Elimination {unsigned id;Rows rows;};
    using History=std::vector<Elimination>;
    unsigned attempts=256;
    bool restore(const History& history,std::size_t remaining,Point& point) {
        if (!remaining) return true;
        const auto& [id,rows]=history[remaining-1];
        std::optional<Int> low,high;
        for (const auto& row:rows) {
            charge();
            auto a=coefficient(row,id);
            auto rest=value(row,point);
            if (a.isNegative()) {
                auto bound=floor_div(rest,-a);
                if (!high || bound.slt(*high)) high=bound;
            } else {
                auto q=floor_div(rest,a);
                need(!q.isMinSignedValue());
                if (!low || (-q).sgt(*low)) low=-q;
            }
        }
        // Projection can lose divisibility. An empty interval here
        // rejects only the current choices, never the entire path.
        if (low && high && !low->sle(*high)) return false;
        std::vector<Int> candidates;
        auto offer=[&](const Int& x) {
            if ((low && x.slt(*low)) || (high && x.sgt(*high))) return;
            if (std::find(candidates.begin(),candidates.end(),x)==candidates.end())
                candidates.push_back(x);
        };
        offer(Int(width,0));
        if (low) offer(*low);
        if (high) offer(*high);
        offer(Int(width,1));
        offer(Int(width,-1,true));
        for (const auto& x:candidates) {
            need(attempts);
            --attempts;
            point.emplace(id,x);
            if (restore(history,remaining-1,point)) return true;
            point.erase(id);
        }
        return false;
    }
    bool project(const Rows& rows,History* history) {
        std::vector<const Poly*> view;
        view.reserve(rows.size());
        for (const auto& row:rows) view.push_back(&row);
        return eliminate(view,history);
    }
    // Unchanged rows belong to an ancestor and remain immutable until
    // recursion returns. Only newly derived inequalities need storage.
    bool eliminate(const std::vector<const Poly*>& rows,History* history) {
        // Unit coefficients keep integral endpoints. Prefer them before
        // minimizing the number of lower/upper pairs.
        struct Costs {unsigned lower=0,upper=0;bool nonunit=false;};
        std::map<unsigned,Costs> counts;
        for (auto row:rows) {
            const auto& p=*row;
            charge();
            if (p.size()==1 && p.begin()->first.empty() && p.begin()->second.isNegative()) return false;
            for (const auto& [key,v]:p) if (!key.empty()) {
                need(key.size()==1);
                auto& cost=counts[key.front()];
                if (v.isNegative()) ++cost.upper;
                else ++cost.lower;
                cost.nonunit|=!v.isOne() && !v.isAllOnes();
            }
        }
        if (counts.empty()) return true;
        auto cost=[](const auto& item){
            const auto& c=item.second;
            return std::pair{c.nonunit,c.lower*c.upper};
        };
        auto id=std::min_element(counts.begin(),counts.end(),[&](const auto& a,const auto& b){
            return cost(a)<cost(b);
        })->first;
        std::deque<Poly> derived;
        std::vector<const Poly*> next;
        next.reserve(rows.size());
        struct Term {const Poly* row;const Int* coefficient;};
        std::vector<Term> lower,upper;
        const Monomial variable{id};
        for (auto p:rows) {
            auto it=p->find(variable);
            if (it==p->end()) next.push_back(p);
            else (it->second.isNegative()?upper:lower).push_back({p,&it->second});
        }
        for (auto lo:lower) for (auto hi:upper) {
            charge();
            auto a=*lo.coefficient,b=-*hi.coefficient;
            need(b.isStrictlyPositive());
            if (!a.isOne() && !b.isOne()) {
                auto d=llvm::APIntOps::GreatestCommonDivisor(a,b);
                a=a.udiv(d);
                b=b.udiv(d);
            }
            Poly joined;
            auto combine=[&](const Poly& row,const Int& scale) {
                for (const auto& [key,v]:row) {
                    if (scale.isOne()) ring.accumulate(joined,key,v);
                    else ring.accumulate(joined,key,product(scale,v));
                }
            };
            combine(*lo.row,b);
            combine(*hi.row,a);
            need(!joined.contains(variable));
            normalize(joined);
            if (nonnegative_constant(joined)) continue;
            if (joined.size()==1 && joined.begin()->first.empty()) return false;
            if (std::none_of(next.begin(),next.end(),[&](auto row){return *row==joined;})) {
                need(next.size()<256);
                next.push_back(&derived.emplace_back(std::move(joined)));
            }
        }
        if (history) {
            auto& step=history->emplace_back(Elimination{id,{}});
            for (auto p:lower) step.rows.push_back(*p.row);
            for (auto p:upper) step.rows.push_back(*p.row);
        }
        return eliminate(next,history);
    }
public:
    explicit LinearSystem(Ring& r):ring(r) {}
    bool witness(const Rows& rows,Point* model=nullptr) {
        Point point;
        auto reduced=rows;
        for (auto& row:reduced) normalize(row);
        History history;
        if (!project(reduced,&history)) return false;
        need(restore(history,history.size(),point));
        // Coordinates that disappeared from one-sided bounds were free
        // and treated as zero in restore. Check all original rows again.
        for (const auto& row:rows) need(!value(row,point).isNegative());
        if (model) *model=std::move(point);
        return true;
    }
    bool inconsistent(Rows rows,const Rows& extra) {
        rows.insert(rows.end(),extra.begin(),extra.end());
        for (const auto& row:rows) for (const auto& [key,v]:row)
            if (key.size()>1) return false;
        for (auto& row:rows) normalize(row);
        return !project(rows,nullptr);
    }
    bool implies(Rows rows,const Rows& extra,const Poly& goal) {
        // The stored coefficients are integers. A strictly negative
        // encoded value is at most -1, even for half-integral forms.
        auto violation=ring.sub({},goal);
        ring.accumulate(violation,{},Int(width,1),true);
        // Independent fields cannot strengthen a bound on a feasible path.
        // Close over all variables linked to the goal before projection.
        // Dropping premises only weakens an implication. Witness construction
        // still checks the full system, including unrelated components.
        rows.insert(rows.end(),extra.begin(),extra.end());
        std::set<unsigned> connected;
        auto include=[&](const Poly& row) {
            for (const auto& [key,v]:row) connected.insert(key.begin(),key.end());
        };
        include(goal);
        auto relevant=[&](const Poly& row) {
            for (const auto& [key,v]:row)
                for (auto id:key) if (connected.contains(id)) return true;
            return false;
        };
        for (;;) {
            auto before=connected.size();
            for (const auto& row:rows) {
                charge();
                if (relevant(row)) include(row);
            }
            if (before==connected.size()) break;
        }
        std::erase_if(rows,[&](const Poly& row){return !relevant(row);});
        rows.push_back(std::move(violation));
        return inconsistent(std::move(rows),{});
    }
};

// For x - y + c >= 0 record the edge x -> y of length c, using node
// zero for the integer constant zero. All weights are doubled, as in Poly.
// With no negative cycle the shortest distances from a fresh source,
// translated to make node zero zero, give an integer witness.
struct Excluded {};
class Bounds {
    struct Edge {unsigned from=0,to=0;Int length=Int(width,0);};
    std::map<std::pair<unsigned,unsigned>,Int> paths;
    static std::optional<Edge> difference(const Poly& p) {
        Edge edge;
        for (const auto& [key,v]:p) {
            if (key.empty()) {
                if (v[0]) return std::nullopt;
                edge.length=v;
            } else if (key.size()!=1) return std::nullopt;
            else if (v==2 && !edge.from) edge.from=key[0]+1;
            else if (v==Int(width,-2,true) && !edge.to) edge.to=key[0]+1;
            else return std::nullopt;
        }
        return edge;
    }
    static Int sum(const Int& a,const Int& b) {
        bool overflow=false;
        auto out=a.sadd_ov(b,overflow);
        need(!overflow);
        return out;
    }
    // Coefficients and path lengths are doubled. Coordinates supplied
    // to the form are ordinary integers, so its value stays doubled.
    template<class Coordinate>
    static bool evaluate(const Poly& p,Coordinate coordinate) {
        Int result(width,0);
        for (const auto& [key,v]:p) {
            if (key.empty()) {result=sum(result,v);continue;}
            // Products are monotone in each nonnegative factor. For a
            // negative coefficient the upper endpoints give the lower
            // bound on the term. Never let a bound overflow wrap around.
            auto term=v;
            for (auto id:key) {
                auto low=coordinate(id+1,false);
                if (key.size()>1 && (!low || low->isNegative())) return false;
                auto x=v.isNegative()?coordinate(id+1,true):low;
                if (!x) return false;
                bool overflow=false;
                term=term.smul_ov(*x,overflow);
                if (overflow) return false;
            }
            result=sum(result,term);
        }
        return !result.isNegative();
    }
    struct Quadratic {
        Int linear=Int(width,0),square=Int(width,0);
        Int minimum(const Int& low,const Int& high) const {
            auto value=[&](const Int& x){return product(sum(product(square,x),linear),x);};
            auto lesser=[](Int a,Int b){return a.slt(b)?a:b;};
            if (!square.isStrictlyPositive()) return lesser(value(low),value(high));
            // ceil(-b / (2a)) and its predecessor bracket the vertex.
            // Divide before negating so even the most negative b is safe.
            auto right=-floor_div(linear,sum(square,square));
            if (right.sle(low)) return value(low);
            if (right.sgt(high)) return value(high);
            return lesser(value(right-1),value(right));
        }
    };
    // Upper bound on y - x, including transitive input and loop facts.
    std::optional<Int> distance_bound(unsigned x,unsigned y) const {
        auto it=paths.find({x,y});
        if (it==paths.end()) return {};
        return it->second.ashr(1);
    }
    // Split off a*(x +/- y)^2 + b*(x +/- y). Only the cross term
    // determines the magnitude of a. Debit both diagonals and both
    // linear terms exactly, even if another pair uses the same axis.
    static Quadratic extract_pair(Quadratic& x,Quadratic& y,const Int& cross,bool plus) {
        auto subtract=[](const Int& a,const Int& b) {
            bool overflow=false;
            auto out=a.ssub_ov(b,overflow);
            need(!overflow);
            return out;
        };
        Quadratic pair;
        pair.square=cross.ashr(1);
        if (!plus) pair.square=-pair.square;
        x.square=subtract(x.square,pair.square);
        y.square=subtract(y.square,pair.square);
        // Prefer the shift of a coordinate whose square is exhausted.
        if (x.square.isZero()) pair.linear=x.linear;
        else if (y.square.isZero()) pair.linear=plus?y.linear:subtract(Int(width,0),y.linear);
        x.linear=subtract(x.linear,pair.linear);
        y.linear=plus?subtract(y.linear,pair.linear):sum(y.linear,pair.linear);
        return pair;
    }
    // Fix the multi-affine axes at one corner. Summing separate minima
    // remains a lower bound even when their minimizers cannot coincide.
    template<class Coordinate>
    bool corner(const Poly& p,Coordinate coordinate,const std::set<unsigned>& squares) const {
        Int result(width,0);
        std::map<unsigned,Quadratic> forms;
        std::map<std::pair<unsigned,unsigned>,Int> mixed;
        for (const auto& [key,v]:p) {
            unsigned first=0,second=0;
            auto term=v;
            for (auto id:key) {
                if (squares.contains(id+1)) {
                    if (second) return false;
                    if (first) second=id+1;
                    else first=id+1;
                    continue;
                }
                auto x=coordinate(id+1,v.isNegative());
                if (!x) return false;
                term=product(term,*x);
            }
            if (!first) result=sum(result,term);
            else if (second && first!=second) {
                auto& coeff=mixed.try_emplace({first,second},width,0).first->second;
                coeff=sum(coeff,term);
            } else {
                auto& form=forms[first];
                auto& coeff=second?form.square:form.linear;
                coeff=sum(coeff,term);
            }
        }
        for (const auto& [pair,cross]:mixed) {
            if (cross.isZero()) continue;
            if (cross[0]) return false; // Halving must be exact.
            auto [x,y]=pair;
            auto& left=forms[x];
            auto& right=forms[y];
            bool negative=left.square.isNegative() && right.square.isNegative();
            bool plus=cross.isNegative()==negative;
            auto part=extract_pair(left,right,cross,plus);
            if (plus) {
                auto xl=coordinate(x,false),xh=coordinate(x,true);
                auto yl=coordinate(y,false),yh=coordinate(y,true);
                if (!xl || !xh || !yl || !yh) return false;
                result=sum(result,part.minimum(sum(*xl,*yl),sum(*xh,*yh)));
            } else {
                auto lower=distance_bound(x,y),upper=distance_bound(y,x);
                if (!lower || !upper) return false;
                result=sum(result,part.minimum(-*lower,*upper));
            }
        }
        for (const auto& [axis,form]:forms) {
            if (form.square.isZero() && form.linear.isZero()) continue;
            auto low=coordinate(axis,false),high=coordinate(axis,true);
            if (!low || !high) return false;
            result=sum(result,form.minimum(*low,*high));
        }
        return !result.isNegative();
    }
public:
    std::vector<Poly> constraints;
    std::vector<Poly> affine;
    std::vector<Poly> equalities;
    std::vector<std::pair<unsigned,bool>> matches; // Path-local byte tests.
    // Successful edge tests and located matches both identify a region.
    // Interior matches never establish a prefix or suffix by themselves.
    std::vector<unsigned> regions;
    std::map<unsigned,bool> outcomes;
    // Containment has no known offset. Never use it as an edge fact.
    std::vector<std::pair<unsigned,bool>> searches;
    std::vector<Poly> counts; // Quotient hints scoped to these path constraints.
    struct Shift { Poly source,high; unsigned amount; };
    std::vector<Shift> shifts;
    struct XorMask { Poly source,masked; Int mask; };
    std::vector<XorMask> xor_masks;
    std::vector<unsigned> decoded; // Canonical integer fields on this path only.
    // A logical shift of an unsigned value is monotone. Transfer
    // endpoints of x-y+c to the quotient without projecting the chain
    // of previous shifts. Graph weights have one extra factor of two.
    std::pair<Int,Int> shifted_range(const Poly& p,unsigned shift,unsigned bits) const {
        Int low(width,0),high=Int::getLowBitsSet(width,bits-shift);
        if (auto e=difference(p)) {
            if (auto d=paths.find({e->from,e->to}); d!=paths.end() && !d->second.isMinSignedValue())
                low=llvm::APIntOps::smax(low,sum(e->length,-d->second).ashr(shift+1));
            if (auto d=paths.find({e->to,e->from}); d!=paths.end())
                high=llvm::APIntOps::smin(high,sum(e->length,d->second).ashr(shift+1));
        }
        return {low,high};
    }
    // Opposite bounds on x-y fix its value only when they coincide.
    // The path from y to x bounds x-y above, in doubled units.
    Poly resolve(Poly p) const {
        auto edge=difference(p);
        if (!edge || edge->from==edge->to) return p;
        auto upper=paths.find({edge->to,edge->from});
        auto lower=paths.find({edge->from,edge->to});
        if (upper==paths.end() || lower==paths.end() || !sum(upper->second,lower->second).isZero()) return p;
        auto value=sum(edge->length,upper->second);
        return value.isZero()?Poly{}:Poly{{{},value}};
    }
    bool implies(const Poly& p) const {
        if (nonnegative_constant(p)) return true;
        if (auto edge=difference(p)) {
            auto it=paths.find({edge->from,edge->to});
            return it!=paths.end() && it->second.sle(edge->length);
        }
        // Normalize w*x - w*y + c >= 0 to y-x <= floor(c/w).
        // This keeps word offsets on the same graph as element indices.
        if (p.size()==2u+p.contains(Monomial{})) {
            auto a=p.rbegin(),b=std::next(a);
            if (a->second.isNegative()) std::swap(a,b);
            if (a->first.size()==1 && b->first.size()==1 &&
                a->second.isStrictlyPositive() && b->second==-a->second) {
                auto bound=distance_bound(a->first.front()+1,b->first.front()+1);
                auto c=p.size()==3?p.begin()->second:Int(width,0);
                if (bound && bound->sle(floor_div(c,a->second))) return true;
            }
        }
        // Independent extrema bound a sum even if those extrema cannot
        // all occur together. Missing endpoints yield no conclusion.
        auto endpoint=[&](unsigned id,bool negative)->std::optional<Int> {
            if (negative) return distance_bound(0,id);
            auto lower=distance_bound(id,0);
            if (!lower) return {};
            return -*lower;
        };
        if (evaluate(p,endpoint)) return true;

        // A box loses relations such as i < n. Factor out a common
        // nonnegative variable so the difference graph can establish
        // n - 1 - i >= 0 directly for i * (n - 1 - i).
        if (p.size()>1 && !p.begin()->first.empty()) {
            for (auto id:p.begin()->first) {
                auto low=endpoint(id+1,false);
                if (!low || low->isNegative()) continue;
                Poly rest;
                for (const auto& [key,v]:p) {
                    auto term=key;
                    auto it=std::find(term.begin(),term.end(),id);
                    if (it==term.end()) break;
                    term.erase(it);
                    rest.emplace(std::move(term),v);
                }
                if (rest.size()!=p.size()) continue;
                if (implies(rest)) return true;
                break; // One chain, strictly decreasing degree.
            }
        }

        // With the squared variables fixed, a multi-affine form takes
        // its minimum at a corner. Use the same endpoint in every
        // occurrence, e.g. in 2*cols - row*cols.
        // Variables confined to linear terms retain their cheapest bound.
        std::vector<unsigned> axes;
        std::set<unsigned> squares;
        bool separately_concave=true;
        for (const auto& [key,v]:p) {
            if (key.size()<2) continue;
            for (std::size_t i=1;i<key.size();++i)
                if (key[i]==key[i-1]) {
                    squares.insert(key[i]+1);
                    if (key.size()!=2 || v.isStrictlyPositive()) separately_concave=false;
                }
            for (auto id:key) {
                if (std::find(axes.begin(),axes.end(),id+1)!=axes.end()) continue;
                if (axes.size()==4) return false; // At most sixteen corners.
                axes.push_back(id+1);
            }
        }
        if (axes.empty()) return false;
        auto check_corners=[&](const std::set<unsigned>& remaining) {
            for (unsigned mask=0;mask<(1u<<axes.size());++mask) {
                if (!corner(p,[&](unsigned id,bool upper) {
                    auto it=std::find(axes.begin(),axes.end(),id);
                    if (it!=axes.end()) upper=mask&(1u<<(it-axes.begin()));
                    return endpoint(id,upper);
                },remaining)) return false;
            }
            return true;
        };
        // A concave quadratic in each coordinate separately attains
        // a minimum at a box corner. Keep shared endpoints consistent.
        if (separately_concave && !squares.empty() && check_corners({})) return true;
        std::erase_if(axes,[&](unsigned id){return squares.contains(id);});
        return check_corners(squares);
    }
    bool feasible(Ring& ring) const {
        if (affine.empty()) return true; // Difference graph checked on insertion.
        if (affine.size()==1 && paths.empty()) return true; // A nonconstant inequality on free inputs.
        return LinearSystem(ring).witness(constraints);
    }
    void assume(const Poly& p,unsigned& fuel) {
        if (implies(p)) return;
        if (p.size()==1 && p.begin()->first.empty()) throw Excluded{};
        if (std::find(affine.begin(),affine.end(),p)!=affine.end()) return;
        constraints.push_back(p);
        auto edge=difference(p);
        if (!edge) {
            for (const auto& [key,v]:p) need(key.size()<=1);
            affine.push_back(p);
            return;
        }
        const auto& [x,y,c]=*edge;
        // A newly shortest path uses the added edge just once. Snapshot
        // both sides before updating the transitive closure in place.
        std::map<unsigned,Int> before{{x,Int(width,0)}},after{{y,Int(width,0)}};
        for (const auto& [pair,weight]:paths) {
            if (pair.second==x) before.emplace(pair.first,weight);
            if (pair.first==y) after.emplace(pair.second,weight);
        }
        // A new byte's upper bound may connect to every earlier
        // variable through zero. If x already reaches j as cheaply,
        // no prefix ending at x can improve its distance to j either.
        std::erase_if(after,[&](const auto& suffix) {
            auto prior=paths.find({x,suffix.first});
            return prior!=paths.end() && prior->second.sle(sum(c,suffix.second));
        });
        for (const auto& [i,a]:before) for (const auto& [j,b]:after) {
            need(fuel);
            --fuel;
            auto length=sum(sum(a,c),b);
            if (i==j && length.isNegative()) throw Excluded{};
            auto [it,inserted]=paths.try_emplace({i,j},length);
            if (!inserted && length.slt(it->second)) it->second=length;
        }
    }
};

struct Residue {
    Poly dividend;
    Poly period;
    bool operator==(const Residue&) const = default;
};
enum class Kind { Unit, List, Chunks, OpaqueItem, OpaqueSome, Predicate, Array, Element, Interval, Remainder, Integer, Order, Equality, NotEqual, Match, Mismatch, Cursor, Next, Present, Pair, Found, Absent, Converted, Rejected, Aggregate, Variant, Parts, PendingSearch };
struct Symbol {
    Kind kind;
    Poly value; // integer, comparison difference, or cursor position
    Poly stop{};
    Poly stride{};
    // A version names an immutable input or the source of a read.
    // For List, a nonzero version proves the whole list is a slice
    // of that input starting at position (empty stride means +1).
    // Version zero retains length only.
    // Different names never imply different contents.
    unsigned version=0;
    Poly position{};
    // Added to the base of a remainder index or an opaque read position.
    std::optional<Residue> residue{};
    bool operator==(const Symbol&) const = default;
};
using State=std::map<Reg,Symbol>;
const Symbol& get(const State& state,Reg id) {
    auto it=state.find(id);
    need(it!=state.end());
    return it->second;
}
const Poly& integer(const Symbol& s) {
    need(s.kind==Kind::Integer);
    return s.value;
}

// Use mathematical integers only while every MIR operation agrees with
// its machine type. All overflow policies coincide inside these bounds.
std::pair<Poly,Poly> limits(const Type& type) {
    need(type.is_fixed_integer() && type.bits<=width-2);
    auto end=Int::getOneBitSet(width,type.bits-type.is_signed());
    return {type.is_signed()?constant(-end):Poly{},constant(end-1)};
}

enum class Phase { Entry, Header, Body, Exit };
class Induction:Ring {
    const Function& fn;
    const VerifiedModule& module;
    State inputs;
    // Register and block IDs belong to one MIR function. Polynomial
    // variables and immutable input versions belong to the whole proof.
    struct Frame {
        const Function* function;
        const State* arguments;
        unsigned depth;
    };
    Frame frame{&fn,&inputs,1};
    Bounds bounds;
    bool ensured=false;
    unsigned iteration=0;
    const bool check_paths;
    const bool expand_calls;
    ProofAccess* observed;
    const HeaderCalls* calls=nullptr;
    std::size_t consumed=0;
    bool describing=false;
    // Multiple arrays can share the same verified branch conditions.
    using Conditions=std::shared_ptr<const std::vector<Poly>>;
    struct Backedge {
        unsigned first_local;
        std::vector<unsigned> hits;
        Conditions conditions;
        std::map<Reg,unsigned> versions;
    };
    struct Cell {
        // With a source version this is an index, otherwise the exact
        // integer computed by the already verified store.
        std::optional<unsigned> source;
        Poly expression;
        std::optional<Poly> upper{}; // Inclusive, only for integer intervals.
    };
    struct CopyPath {
        Conditions conditions;
        Cell cell;
    };
    struct RowLayout {
        Poly width;
        unsigned column;
        Cell cell;
    };
    struct Write {
        unsigned previous;
        Symbol index,element;
        std::optional<Poly> length{};
        int direction=0;
        // Periodic source index = element.position + (index + phase) % period.
        // Direction zero denotes a separate source without an adjacent seed.
        Poly period{};
        Poly phase{};
        // For interleaved copies each lane has its own source and step.
        std::vector<std::pair<Symbol,int>> pattern{};
        std::vector<CopyPath> paths{};
        // Concatenation extends the previous version by a whole Bytes
        // value. Its contents can themselves be the result of a loop.
        unsigned suffix=0;
        // A later loop may read the summary while using a different index.
        unsigned iteration=0;
        std::optional<RowLayout> rows{};
    };
    unsigned serial=0;
    // Keep nested products and variants as immutable nodes. Copying a
    // register copies only the handle, even for heavily shared subtrees.
    struct Node { unsigned tag; std::vector<Symbol> fields; };
    std::map<unsigned,Node> nodes;
    Symbol construct(const Instruction& inst,const State& state) {
        need(fuel>=inst.operands.size());
        fuel-=inst.operands.size();
        // Packed list runs are not individual records.
        if (inst.op==Op::List) need(!inst.index);
        Node node{inst.op==Op::MakeVariant?*inst.index:0,{}};
        for (auto id:inst.operands) node.fields.push_back(get(state,id));
        nodes.emplace(++serial,std::move(node));
        auto kind=inst.op==Op::MakeVariant?Kind::Variant:
                  inst.op==Op::List?Kind::Parts:Kind::Aggregate;
        return {kind,kind==Kind::Parts?constant(Int(width,inst.operands.size())):Poly{},{},{},serial};
    }
    std::map<unsigned,Write> writes;
    struct Slice {unsigned source;Poly extent,first,step;Poly count{};};
    std::map<unsigned,Slice> slices;
    struct PatternTest {
        unsigned source,pattern;
        bool suffix;
        const Value* literal;
        Poly start,length;
        bool anywhere=false;
    };
    std::map<unsigned,PatternTest> tests;
    struct Location {
        unsigned region;
        Poly lower,upper;
        bool guaranteed;
        unsigned excluded=0;
    };
    std::map<unsigned,Location> locations;
    std::map<unsigned,const Value*> byte_literals;
    struct Predicate {const Function* fn;State captures;};
    std::map<unsigned,Predicate> predicates;
    Symbol array(const Type& type) {
        need(type.is_array() && type.sequence_element().is_integer());
        return {Kind::Array,constant(Int(width,type.extent)),{},{},++serial};
    }
    const Block& jump(const Block& b) const {
        need(b.exit.kind==ExitKind::Jump);
        return frame.function->blocks[b.exit.edges[0].target];
    }
    State bind(const Function& target,const State& arguments,const Edge& edge,const State& state) {
        need(fuel>=arguments.size()+edge.arguments.size());
        fuel-=arguments.size()+edge.arguments.size();
        State out=arguments;
        const auto& params=target.blocks[edge.target].parameters;
        for (std::size_t j=0;j<params.size();++j)
            out.emplace(params[j].id,get(state,edge.arguments[j]));
        return out;
    }
    State bind(const Edge& edge,const State& state) {
        return bind(*frame.function,*frame.arguments,edge,state);
    }
    Symbol range(const Function& callee,const Instruction& inst,const State& state,Phase phase) {
        const auto& args=inst.operands;
        if ((phase==Phase::Entry || phase==Phase::Body) && callee.result.nominal=="Range" && args.size()==3) {
            need(callee.parameters[0].type.is_integer());
            auto step=bounds.resolve(integer(get(state,args[2])));
            need(step.size()==1 && step.begin()->first.empty() && !step.begin()->second[0]);
            return {Kind::Cursor,integer(get(state,args[0])),integer(get(state,args[1])),step};
        }
        need(phase==Phase::Header && args.size()==1 && callee.result.nominal=="Option");
        auto cursor=get(state,args[0]);
        // The cursor is opaque. Its virtual position may pass the stop,
        // but then next returns None just as for the clamped cursor.
        need(cursor.kind==Kind::Cursor);
        cursor.kind=Kind::Next;
        return cursor;
    }
    Poly literal(const Value& v) {
        need(v.type.is_integer() && v.bits.getBitWidth()<width);
        return constant(v.type.is_signed()?v.bits.sext(width):v.bits.zext(width));
    }
    // Initial contents belong only to the fresh constructor version.
    // Coalesce equal neighbours so a symbolic read can cover an entire run.
    struct Run {
        std::uint64_t begin,end;
        Poly value;
    };
    std::map<unsigned,std::vector<Run>> initial;
    Symbol initialized_array(const Instruction& inst,const State& state) {
        const bool bytes=inst.result.type.is_blob();
        const auto n=bytes?inst.literal->data.size():inst.result.type.extent;
        auto result=bytes?Symbol{Kind::Array,constant(Int(width,n)),{},{},++serial}:array(inst.result.type);
        if (bytes) byte_literals.emplace(result.version,&*inst.literal);
        if (!n) return result;
        if (inst.op==Op::ArrayFill) {
            const auto& fill=get(state,inst.operands.at(0));
            if (fill.kind==Kind::Integer) initial[result.version].push_back({0,n,fill.value});
            return result;
        }
        // Literal scans are optional. Keep the opaque array for large
        // constants rather than spending the entire proof budget on them.
        if (n>fuel/2) return result;
        fuel-=n;
        auto& runs=initial[result.version];
        for (std::uint64_t i=0;i<n;++i) {
            Poly value;
            if (bytes) {
                value=number(static_cast<unsigned char>(inst.literal->data.bytes()[i]));
            } else if (inst.op==Op::Constant) {
                const auto& elem=inst.literal->items()[i];
                if (elem.bits.getBitWidth()>=width) continue;
                value=literal(elem);
            } else {
                const auto& elem=get(state,inst.operands[i]);
                if (elem.kind!=Kind::Integer) continue;
                value=elem.value;
            }
            if (!runs.empty() && runs.back().end==i && runs.back().value==value)
                runs.back().end=i+1;
            else runs.push_back({i,i+1,std::move(value)});
        }
        return result;
    }
    // All facts are nonnegative on this path. An obligation follows
    // when subtracting a subset leaves a nonnegative constant. Never
    // assume a helper's contract to establish its own validity.
    bool nonnegative(const Poly& goal,Phase phase,const Symbol* guard) {
        if (bounds.implies(goal)) return true;
        if (std::find(bounds.affine.begin(),bounds.affine.end(),goal)!=bounds.affine.end()) return true;
        std::vector<Poly> facts;
        if (phase==Phase::Body || phase==Phase::Header)
            facts.push_back(variable(iteration));
        if (guard) facts.push_back(sub(distance(*guard),number(1)));
        // Try each input inequality against the two local facts before
        // invoking projection. Never enumerate subsets of input clauses.
        for (unsigned mask=0;mask<(1u<<facts.size());++mask) {
            auto rest=goal;
            for (std::size_t i=0;i<facts.size();++i)
                if (mask&(1u<<i)) rest=sub(std::move(rest),facts[i]);
            if (mask && bounds.implies(rest)) return true;
            for (const auto& row:bounds.affine) {
                if (bounds.implies(sub(rest,row))) return true;
                // Byte positions often contain a positive multiple of a
                // packed count. Only use an exact positive integer factor.
                auto first=row.rbegin();
                if (first->first.empty()) continue;
                auto it=rest.find(first->first);
                if (it==rest.end() || it->second.isNegative()!=first->second.isNegative() ||
                    it->second.abs().ule(first->second.abs())) continue;
                auto factor=it->second.sdiv(first->second);
                if (factor.getActiveBits()>16 || !it->second.srem(first->second).isZero()) continue;
                if (bounds.implies(sub(rest,mul(row,constant(factor))))) return true;
            }
        }
        // A straight-line inner step has local facts outside the graph.
        // Include them for products such as width * (row * cols + col).
        if (!facts.empty() && std::any_of(goal.begin(),goal.end(),[](const auto& term) {
                return term.first.size()>1;
            })) {
            auto scoped=bounds;
            try {
                for (const auto& fact:facts)
                    if (std::all_of(fact.begin(),fact.end(),[](const auto& term){return term.first.size()<=1;}))
                        scoped.assume(fact,fuel);
            } catch (const Excluded&) {return true;}
            return scoped.implies(goal);
        }
        // Even difference-only premises can imply a sum through a
        // shared variable, e.g. i < n and m >= 0 imply i < n + m.
        // Two unequal coefficients may also require projection, e.g.
        // n == count and n >= 0 imply 24*n >= count.
        const auto terms=goal.size()-goal.contains(Monomial{});
        const bool multiple=terms>2 || (terms==2 &&
            goal.rbegin()->second.abs()!=std::next(goal.rbegin())->second.abs());
        return (!bounds.affine.empty() || !facts.empty() || multiple) &&
               LinearSystem(*this).implies(bounds.constraints,facts,goal);
    }
    bool same_position(const Poly& x,const Poly& y,Phase phase,const Symbol* guard) {
        auto fixed=[](const Poly& p) {return p.empty() || (p.size()==1 && p.begin()->first.empty());};
        if (fixed(x) && fixed(y)) return x==y;
        return x==y || (nonnegative(sub(x,y),phase,guard) && nonnegative(sub(y,x),phase,guard));
    }
    // A later branch may establish that a summarized copy was empty
    // or mapped every position to itself.
    unsigned effective_version(unsigned version,Phase phase,const Symbol* guard) {
        while (writes.contains(version)) {
            need(fuel);
            --fuel;
            const auto& w=writes.at(version);
            if (!w.length) break;
            bool identity=!w.rows && w.paths.empty() && w.pattern.empty() && w.direction==1 && w.element.version==w.previous &&
                          same_position(w.index.value,w.element.position,phase,guard);
            if (!identity && !same_position(*w.length,{},phase,guard)) break;
            version=w.previous;
        }
        return version;
    }
    // Only remove integer multiples of the divisor. For a symbolic
    // period a reduced polynomial is a congruence representative, not
    // necessarily the value of the remainder.
    Poly reduce_mod(Poly p,const Poly& period) {
        need(!period.empty());
        const auto& [term,divisor]=*period.rbegin();
        if (term.empty()) {
            // Coefficients and the constant divisor are both doubled.
            need(divisor.isStrictlyPositive() && !divisor[0]);
            for (auto& [key,v]:p) {
                v=v.srem(divisor);
                if (v.isNegative()) v+=divisor;
            }
            std::erase_if(p,[](const auto& entry){return entry.second.isZero();});
        } else if (std::all_of(period.begin(),period.end(),[](const auto& t){return t.first.size()<=1;})) {
            // For an affine period each pass lowers the power of the
            // selected variable. Only exact integer quotients are safe:
            // a shift by half a period can change the selected element.
            need(!divisor.isMinSignedValue());
            for (;;) {
                Poly quotient;
                for (const auto& [key,v]:p) {
                    auto it=std::find(key.begin(),key.end(),term.front());
                    if (it==key.end()) continue;
                    need(!v.isMinSignedValue());
                    if (!v.srem(divisor).isZero()) continue;
                    auto q=v.sdiv(divisor);
                    need(q.isSignedIntN(width-1));
                    auto powers=key;
                    powers.erase(powers.begin()+(it-key.begin()));
                    accumulate(quotient,powers,q.shl(1));
                }
                if (quotient.empty()) break;
                p=sub(std::move(p),mul(period,quotient));
            }
        }
        return p;
    }
    Symbol remainder(Poly dividend,const Poly& period) {
        auto p=reduce_mod(std::move(dividend),period);
        if (p.empty()) return {Kind::Integer,{}};
        if (period.rbegin()->first.empty() && p.size()==1 && p.begin()->first.empty()) {
            need(!p.begin()->second[0]);
            return {Kind::Integer,std::move(p)};
        }
        Symbol value{Kind::Remainder,{},sub(period,number(1))};
        value.residue=Residue{std::move(p),period};
        return value;
    }
    // A constant residue identifies which store produced this element.
    // Poly coefficients are doubled. For nonconstant terms require exact
    // divisibility by 2*n, so the quotient is integral on every input.
    std::optional<Symbol> select_lane(const Write& w,Poly offset) {
        const int n=static_cast<int>(w.pattern.size());
        auto reduced=reduce_mod(offset,number(n));
        unsigned lane=0;
        if (!reduced.empty()) {
            if (reduced.size()!=1 || !reduced.begin()->first.empty()) return {};
            const auto& rem=reduced.begin()->second;
            if (rem[0]) return {};
            lane=static_cast<unsigned>(rem.getZExtValue()/2);
        }
        offset=sub(std::move(offset),number(lane));
        for (auto& [term,v]:offset) v=v.sdiv(Int(width,n));
        auto [value,step]=w.pattern[lane];
        if (value.kind==Kind::Integer) value.value=at_iteration(value.value,offset,w.iteration);
        else value.position=add(value.position,mul(offset,number(step)));
        return value;
    }
    // Substitute the unique writing iteration simultaneously in every
    // monomial. The replacement can itself mention an outer loop index.
    Poly at_iteration(const Poly& form,const Poly& k) {
        return at_iteration(form,k,iteration);
    }
    Poly at_iteration(const Poly& form,const Poly& k,unsigned id) {
        need(fuel);
        --fuel;
        Poly result;
        for (const auto& [key,v]:form) {
            auto [first,last]=std::equal_range(key.begin(),key.end(),id);
            if (first==last) {
                accumulate(result,key,v);
                continue;
            }
            Monomial rest(key.begin(),first);
            rest.insert(rest.end(),last,key.end());
            Poly term{{std::move(rest),v}};
            for (;first!=last;++first) term=mul(term,k);
            result=add(std::move(result),term);
        }
        return result;
    }
    std::optional<Cell> select_row(const Write& w,const Poly& offset,Phase phase,const Symbol* guard) {
        const auto& layout=*w.rows;
        // Guess the quotient from terms divisible by the row width.
        // Validate the remainder for this index before using either coordinate.
        auto multiples=offset;
        const auto& divisor=layout.width.begin()->second;
        std::erase_if(multiples,[&](const auto& term) {
            return !term.first.empty() && !term.second.srem(divisor).isZero();
        });
        auto row=floor_polynomial(multiples,layout.width);
        if (!row) return {};
        auto col=sub(offset,mul(*row,layout.width));
        if (!nonnegative(col,phase,guard) ||
            !nonnegative(sub(sub(layout.width,col),number(1)),phase,guard)) return {};
        auto form=at_iteration(layout.cell.expression,*row,w.iteration);
        if (at_iteration(*row,{},layout.column)!=*row) return {};
        return Cell{layout.cell.source,at_iteration(form,col,layout.column)};
    }
    std::optional<Cell> select_path(const Write& w,const Poly& offset,Phase phase,const Symbol* guard) {
        auto k=w.direction>0?offset:sub(sub(*w.length,number(1)),offset);
        std::optional<Cell> result;
        for (const auto& path:w.paths) {
            bool excluded=false;
            for (const auto& row:*path.conditions) {
                if (nonnegative(sub(number(-1),at_iteration(row,k,w.iteration)),phase,guard)) {
                    excluded=true;
                    break;
                }
            }
            if (excluded) continue;
            auto expression=at_iteration(path.cell.expression,k,w.iteration);
            Cell current{path.cell.source,std::move(expression)};
            if (path.cell.upper) current.upper=at_iteration(*path.cell.upper,k,w.iteration);
            if (!result) {result=std::move(current);continue;}
            if (result->source!=current.source) return {};
            if (result->source) {
                if (!same_position(result->expression,current.expression,phase,guard)) return {};
                continue;
            }
            // Every feasible path must fit. Keep an exact value when the
            // alternatives agree, otherwise take the enclosing interval.
            auto low=result->expression,high=result->upper.value_or(low);
            auto top=current.upper.value_or(current.expression);
            if (nonnegative(sub(low,current.expression),phase,guard)) low=current.expression;
            else if (!nonnegative(sub(current.expression,low),phase,guard)) return {};
            if (nonnegative(sub(top,high),phase,guard)) high=top;
            else if (!nonnegative(sub(high,top),phase,guard)) return {};
            result=Cell{std::nullopt,low};
            if (low!=high) result->upper=std::move(high);
        }
        return result;
    }
    const Poly* initial_value(unsigned version,const Symbol& index,auto holds) {
        if (auto it=initial.find(version);it!=initial.end()) {
            const auto& high=index.kind==Kind::Integer?index.value:index.stop;
            for (const auto& run:it->second) {
                need(fuel);
                --fuel;
                if (holds(sub(index.value,constant(Int(width,run.begin)))) &&
                    holds(sub(constant(Int(width,run.end-1)),high)))
                    return &run.value;
            }
        }
        return nullptr;
    }
    bool restores(unsigned original,const Symbol& index,const Symbol& element,auto holds) {
        if (element.kind!=Kind::Integer) return false;
        auto value=initial_value(original,index,holds);
        return value && (*value==element.value ||
                         (holds(sub(*value,element.value)) && holds(sub(element.value,*value))));
    }
    // A positive literal test determines bytes only in its own version
    // and only at offsets proved to be within the matched pattern.
    std::optional<unsigned> matched_byte(unsigned version,const Symbol& index) {
        if (index.kind!=Kind::Integer) return {};
        for (auto id:bounds.regions) {
            need(fuel);
            --fuel;
            const auto& test=tests.at(id);
            if (test.source!=version || !test.literal) continue;
            auto offset=bounds.resolve(sub(index.value,test.start));
            if (!nonnegative_constant(offset)) continue;
            auto pos=offset.empty()?0:offset.begin()->second.lshr(1).getLimitedValue();
            const auto& bytes=test.literal->data.bytes();
            if (pos<bytes.size() && (offset.empty() || !offset.begin()->second[0]))
                return static_cast<unsigned char>(bytes[pos]);
        }
        return {};
    }
    Symbol read(unsigned version,Symbol index,const Type& type,Phase phase,const Symbol* guard) {
        // Walk newest first. An unresolved alias hides all earlier writes.
        // Keep the unresolved version so a repeated read is still congruent.
        bool redirected=false;
        for (;;) {
            if (auto byte=matched_byte(version,index)) return {Kind::Integer,number(*byte)};
            // Follow at most one dynamic match. A pattern can itself be
            // a view of the receiver and must not create a read cycle.
            if (!redirected && index.kind==Kind::Integer) {
                for (auto id:bounds.regions) {
                    need(fuel);
                    --fuel;
                    const auto& test=tests.at(id);
                    if (!test.pattern || version!=test.source) continue;
                    auto offset=sub(index.value,test.start);
                    if (!nonnegative(offset,phase,guard) ||
                        !nonnegative(sub(sub(test.length,offset),number(1)),phase,guard)) continue;
                    index.value=std::move(offset);
                    version=test.pattern;
                    redirected=true;
                    break;
                }
                if (redirected) continue;
            }
            if (!slices.contains(version) && !writes.contains(version)) break;
            need(fuel);
            --fuel;
            if (auto it=slices.find(version);it!=slices.end()) {
                if (index.kind!=Kind::Integer) break;
                const auto& view=it->second;
                index.value=add(view.first,mul(index.value,view.step));
                version=view.source;
                continue;
            }
            const auto& w=writes.at(version);
            if (w.length) {
                if (index.kind!=Kind::Integer) break;
                if (!w.period.empty()) {
                    // Include the seed itself. Each dependency moves by
                    // one period toward that seed and preserves the residue.
                    auto start=w.direction>0?w.element.position:w.index.value;
                    auto offset=sub(index.value,start);
                    auto span=w.direction?add(*w.length,w.period):*w.length;
                    if (nonnegative(offset,phase,guard) &&
                        nonnegative(sub(sub(span,offset),number(1)),phase,guard)) {
                        // Resolve the source version, including any seed
                        // initialization before the loop.
                        const auto& base=w.element.position;
                        index=remainder(add(index.value,w.phase),w.period);
                        index.value=add(index.value,base);
                        if (index.residue) index.stop=add(index.stop,base);
                        version=w.element.version;
                        continue;
                    }
                }
                auto offset=sub(index.value,w.index.value);
                // A fixed position before an appended suffix belongs to
                // the prefix. Avoid projecting the unrelated field bounds
                // on every hop back through a multi-byte header.
                if (w.suffix && offset.size()==1 && offset.begin()->first.empty() &&
                    offset.begin()->second.isNegative()) {
                    version=w.previous;
                    continue;
                }
                auto remaining=sub(*w.length,offset);
                if (nonnegative(offset,phase,guard) &&
                    nonnegative(sub(remaining,number(1)),phase,guard)) {
                    if (!w.period.empty()) break;
                    if (w.suffix) {
                        version=w.suffix;
                        index.value=std::move(offset);
                        continue;
                    }
                    if (w.rows || !w.paths.empty()) {
                        auto cell=w.rows?select_row(w,offset,phase,guard):select_path(w,offset,phase,guard);
                        if (!cell) break;
                        if (cell->upper)
                            return {Kind::Interval,std::move(cell->expression),std::move(*cell->upper),{},version,index.value};
                        if (!cell->source) return {Kind::Integer,std::move(cell->expression)};
                        version=*cell->source;
                        index.value=std::move(cell->expression);
                        continue;
                    }
                    if (!w.pattern.empty()) {
                        if (auto value=select_lane(w,std::move(offset))) return *value;
                        break;
                    }
                    Symbol result=w.element;
                    if (w.direction) result.position=add(result.position,offset,w.direction<0);
                    return result;
                }
                if (!nonnegative(sub(w.index.value,add(index.value,number(1))),phase,guard) &&
                    !nonnegative(sub(offset,*w.length),phase,guard)) break;
                version=w.previous;
                continue;
            }
            if (index==w.index) return w.element;
            if (index.kind!=Kind::Integer || w.index.kind!=Kind::Integer) break;
            const auto& x=index.value;
            const auto& y=w.index.value;
            if (same_position(x,y,phase,guard)) return w.element;
            if (!nonnegative(sub(sub(x,y),number(1)),phase,guard) &&
                !nonnegative(sub(sub(y,x),number(1)),phase,guard)) break;
            version=w.previous;
        }
        // A possibly overlapping write leaves version at that write,
        // never at its initializer. Check the full range of possible indices.
        if (auto value=initial_value(version,index,[&](const Poly& p){return nonnegative(p,phase,guard);}))
            return {Kind::Integer,*value};
        Symbol value{Kind::Element,{}};
        if (type.is_fixed_integer() && type.bits<=width-2) {
            auto [min,max]=limits(type);
            value={Kind::Interval,std::move(min),std::move(max)};
        }
        if (index.kind==Kind::Integer || index.kind==Kind::Remainder) {
            value.residue=index.residue;
            value.version=version;
            value.position=index.value;
        } else {
            // An interval does not uniquely identify a position.
            value.version=++serial;
        }
        return value;
    }
    Symbol arithmetic(const Type& type,Poly result,Phase phase,const Symbol* guard) {
        if (!type.is_big_integer()) {
            auto [low,high]=limits(type);
            need(nonnegative(sub(result,low),phase,guard));
            need(nonnegative(sub(high,result),phase,guard));
        }
        return {Kind::Integer,std::move(result)};
    }
    // All nonconstant monomials evaluate to integers. Their coefficients
    // share a divisor, so a different constant residue excludes equality.
    bool excludes_zero(const Poly& value) {
        auto offset=value.find(Monomial{});
        if (offset==value.end()) return false;
        Int divisor(width,0);
        for (const auto& [key,v]:value) if (!key.empty()) {
            need(fuel);
            --fuel;
            if (v.isMinSignedValue()) return false;
            divisor=llvm::APIntOps::GreatestCommonDivisor(divisor,v.abs());
            if (divisor.isOne()) return false;
        }
        return !divisor.isZero() && !offset->second.srem(divisor).isZero();
    }
    // A failed obligation can suggest inputs, never a proof or a
    // diagnostic. The interpreter must reproduce the failure from entry.
    void suggest_replay(const Symbol& test,Phase phase,const Symbol* guard) {
        if (!replay_hint || !replay_hint->empty() || test.kind!=Kind::Order) return;
        // Speculative induction attempts may be retried. Keep their
        // proof budget independent of this one diagnostic query.
        auto* output=std::exchange(replay_hint,nullptr);
        llvm::SaveAndRestore<unsigned> budget(fuel);
        auto rows=bounds.constraints;
        if (phase==Phase::Body || phase==Phase::Header) rows.push_back(variable(iteration));
        if (guard) rows.push_back(sub(distance(*guard),number(1)));
        // Order is true exactly when the integral expression is positive.
        rows.push_back(sub({},test.value));
        for (const auto& row:rows) for (const auto& [key,v]:row) need(key.size()<=1);
        std::map<unsigned,Int> point;
        if (!LinearSystem(*this).witness(rows,&point)) return;
        std::vector<Value> args;
        for (unsigned i=0;i<fn.parameters.size();++i) {
            const auto& type=fn.parameters[i].type;
            const auto x=point.contains(i)?point.at(i):Int(width,0);
            if (type.is_big_integer()) args.push_back(Value::big_integer(x));
            else {
                need(type.is_fixed_integer() && type.bits<width);
                need(type.is_signed()?x.isSignedIntN(type.bits):x.isIntN(type.bits));
                args.push_back(Value::integer(type,x.trunc(type.bits)));
            }
        }
        *output=std::move(args);
    }
    bool decide(const Symbol& test,Phase phase,const Symbol* guard) {
        if (test.kind==Kind::Equality || test.kind==Kind::NotEqual) {
            if (test.value.empty() || (nonnegative(test.value,phase,guard) &&
                                      nonnegative(sub({},test.value),phase,guard)))
                return test.kind==Kind::Equality;
            need(excludes_zero(test.value) || nonnegative(sub(test.value,number(1)),phase,guard) ||
                 nonnegative(sub(number(-1),test.value),phase,guard));
            return test.kind==Kind::NotEqual;
        }
        need(test.kind==Kind::Order);
        // Decide a known false branch directly when walking a callee.
        // Leave general implications to the solver, including vacuous
        // obligations under a contradictory loop guard.
        if (expand_calls && phase==Phase::Entry && !guard) {
            auto no=sub({},test.value);
            if (bounds.implies(no) || std::find(bounds.affine.begin(),bounds.affine.end(),no)!=bounds.affine.end())
                return false;
        }
        if (nonnegative(sub(test.value,number(1)),phase,guard)) return true;
        need(nonnegative(sub({},test.value),phase,guard));
        return false;
    }
    struct Witnesses {
        const Bounds& outer;
        unsigned index;
        std::vector<Poly> positions{};
        bool full() const {return positions.size()>=16;}
        void suggest(const Poly& value) {
            if (!full() && std::find(positions.begin(),positions.end(),value)==positions.end())
                positions.push_back(value);
        }
        // For a*i + rest > 0, the transition in sign(a)*i is between
        // floor(-rest/abs(a)) and its successor. Only the constant may
        // need rounding. Every proposed position must be integer-valued.
        void comparison(const Symbol& test,unsigned& fuel) {
            if (full() || (test.kind!=Kind::Order && test.kind!=Kind::Equality && test.kind!=Kind::NotEqual))
                return;
            auto slope=test.value.find({index});
            if (slope==test.value.end() || slope->second.isMinSignedValue()) return;
            const auto divisor=slope->second.abs();
            const bool reverse=slope->second.isNegative();
            Poly position;
            Int offset(width,0);
            auto rest=test.value;
            rest.erase({index});
            for (const auto& [key,v]:outer.resolve(std::move(rest))) {
                if (!fuel) return;
                --fuel;
                if (key.size()>1 || !v.isSignedIntN(width-3)) return;
                if (key.empty()) {
                    if (test.kind!=Kind::Order && !v.srem(divisor).isZero()) return;
                    offset=floor_div(-v,divisor);
                } else {
                    if (key.front()>=index || !v.srem(divisor).isZero()) return;
                    auto q=v.sdiv(divisor);
                    position.emplace(key,(reverse?q:-q).shl(1));
                }
            }
            auto offer=[&](const Int& x) {
                if (x.isZero()) position.erase(Monomial{});
                else position[Monomial{}]=(reverse?-x:x).shl(1);
                suggest(position);
            };
            offer(offset);
            if (test.kind==Kind::Order) offer(offset+1);
        }
    };
    // Mathematical expression only. The proof must also establish that
    // each integer result fits its MIR type before accepting the block.
    Symbol expression(Op op,const Poly& lhs,const Poly& rhs) {
        if (is_ordering(op)) {
            // Store every order test as a strict positive difference.
            auto gap=(op==Op::Less || op==Op::LessEqual)?sub(rhs,lhs):sub(lhs,rhs);
            if (op==Op::LessEqual || op==Op::GreaterEqual) gap=add(gap,number(1));
            return {Kind::Order,std::move(gap)};
        }
        if (op==Op::Equal || op==Op::NotEqual)
            return {op==Op::Equal?Kind::Equality:Kind::NotEqual,sub(lhs,rhs)};
        need(op==Op::Add || op==Op::Sub || op==Op::Mul);
        return {Kind::Integer,op==Op::Mul?mul(lhs,rhs):add(lhs,rhs,op==Op::Sub)};
    }
    // A checked operation can overflow *after* a match. Recover a hint
    // from the failed block using mathematical arithmetic in a discarded
    // state. This path always fails the original proof attempt.
    void recover_hint(std::span<const Instruction> code,State& state,Witnesses& hints) {
        for (const auto& inst:code) {
            need(fuel);
            --fuel;
            if (state.contains(inst.result.id)) continue;
            auto id=inst.result.id;
            if (inst.op==Op::Constant) {
                state.emplace(id,Symbol{Kind::Integer,literal(*inst.literal)});
                continue;
            }
            need(!inst.operands.empty());
            const auto& lhs=integer(get(state,inst.operands[0]));
            if (inst.op==Op::Neg) {
                state.emplace(id,Symbol{Kind::Integer,sub({},lhs)});
                continue;
            }
            need(inst.literal || inst.operands.size()==2);
            auto rhs=inst.literal?literal(*inst.literal):integer(get(state,inst.operands[1]));
            auto value=expression(inst.op,lhs,rhs);
            if (value.kind!=Kind::Integer) {
                hints.comparison(value,fuel);
                return;
            }
            state.emplace(id,std::move(value));
        }
    }
    // Check the predicate on every feasible branch, including short
    // circuit expressions. The prefix before a witness only needs safety.
    void check_predicate(const Function& target,const State& args,BlockId id,State state,unsigned depth,
                         std::optional<bool> expected,Witnesses* hints) {
        need(++visits<=128);
        const auto& block=target.blocks[id];
        const auto& exit=block.exit;
        std::span<const Instruction> code=block.instructions;
        // A terminal equality cannot trap. On a safety-only path the
        // operands (including both indexed reads) still need checking,
        // but distinct positions need not have known equal contents.
        if (!expected && exit.kind==ExitKind::Return && !code.empty() &&
            exit.value==code.back().result.id && (code.back().op==Op::Equal || code.back().op==Op::NotEqual))
            code=code.first(code.size()-1);
        try {
            execute(code,state,Phase::Entry,nullptr,depth,&target);
        } catch (const Unsupported&) {
            if (hints) recover_hint(code,state,*hints);
            throw;
        }
        if (hints && (exit.kind==ExitKind::Branch || exit.kind==ExitKind::Return))
            hints->comparison(get(state,*exit.value),fuel);
        if (exit.kind==ExitKind::Return) {
            if (expected) need(decide(get(state,*exit.value),Phase::Entry,nullptr)==*expected);
            return;
        }
        need(exit.kind==ExitKind::Jump || exit.kind==ExitKind::Branch);
        auto follow=[&](bool truth) {
            const auto& edge=exit.edges[truth?0:1];
            check_predicate(target,args,edge.target,bind(target,args,edge,state),depth,expected,hints);
            return true;
        };
        if (exit.kind==ExitKind::Jump) follow(true);
        else split(get(state,*exit.value),false,follow);
    }
    static constexpr unsigned max_predicate_depth=30;
    Symbol quantify(const Symbol& cursor,const Symbol& predicate,unsigned depth,bool identity) {
        need(cursor.kind==Kind::Cursor && predicate.kind==Kind::Predicate && depth<=max_predicate_depth);
        const bool descending=cursor.stride.begin()->second.isNegative();
        auto magnitude=descending?sub({},cursor.stride):cursor.stride;
        const bool unit=magnitude==number(1);
        const auto& closure=predicates.at(predicate.version);
        const auto& target=*closure.fn;
        need(target.visible_parameter_count()==1 && target.result.kind==TypeKind::Bool);
        const auto saved=bounds;
        Witnesses candidates{saved,static_cast<unsigned>(fn.parameters.size()+2+depth)};
        auto check=[&](const Poly& position,std::optional<bool> expected,Witnesses* hints=nullptr) {
            State args=closure.captures;
            args.emplace(target.parameters.front().id,Symbol{Kind::Integer,position});
            check_predicate(target,args,0,args,depth+2,expected,hints);
        };
        auto gap=[&](const Poly& from,const Poly& to) {
            return descending?sub(from,to):sub(to,from);
        };
        // RangeAdvance clamps an overshoot to the exclusive stop. The
        // yielded positions are exactly start + k*stride for k >= 0
        // before that stop. Keep the simpler position variable for ±1.
        auto position_of=[&](const Poly& k) {
            return add(cursor.value,mul(cursor.stride,k));
        };
        auto prefix=[&](const Poly& stop,std::optional<bool> expected) {
            if (stop==cursor.value) return;
            auto index=variable(candidates.index);
            try {
                if (unit) bounds.assume(gap(cursor.value,index),fuel);
                else {
                    bounds.assume(index,fuel);
                    index=position_of(index);
                }
                bounds.assume(sub(gap(index,stop),number(1)),fuel);
            } catch (const Excluded&) {return;}
            if (bounds.feasible(*this)) check(index,expected,expected?&candidates:nullptr);
        };
        try {
            prefix(cursor.stop,identity);
            bounds=saved;
            return {Kind::Order,number(identity)};
        } catch (const Unsupported&) {
            bounds=saved;
        }

        // A short-circuit result needs a reachable witness. Candidate
        // expressions are hints only. Verify membership, the result there,
        // and safety at every earlier position under the original facts.
        // Comparison hints above solve for k on a strided range.
        if (!unit) for (auto& k:candidates.positions) k=position_of(k);
        candidates.suggest(cursor.value);
        candidates.suggest(sub(cursor.stop,cursor.stride));
        Witnesses boundaries{saved,candidates.index};
        for (const auto& [id,capture]:closure.captures) {
            if (capture.kind==Kind::Integer) candidates.suggest(capture.value);
            if (capture.kind!=Kind::Array) continue;
            // A recent store suggests a position, never a fact about
            // the final contents. Reads still resolve all later writes.
            auto version=capture.version;
            while (!candidates.full() && writes.contains(version)) {
                need(fuel);
                --fuel;
                const auto& write=writes.at(version);
                if (write.index.kind==Kind::Integer && !write.length) candidates.suggest(write.index.value);
                version=write.previous;
            }
            if (auto it=initial.find(version);it!=initial.end()) {
                for (const auto& run:it->second) {
                    if (boundaries.full()) break;
                    boundaries.suggest(constant(Int(width,run.begin)));
                    boundaries.suggest(constant(Int(width,run.end-1)));
                }
            }
        }
        for (const auto& block:target.blocks) {
            if (candidates.full()) break;
            for (const auto& inst:block.instructions) {
                if (candidates.full()) break;
                need(fuel);
                --fuel;
                if (inst.literal && inst.literal->type.is_integer() && inst.literal->bits.getBitWidth()<width)
                    candidates.suggest(literal(*inst.literal));
            }
        }
        // Preserve the priority of predicate and store hints. A run
        // boundary is only a candidate, even if its old value is known.
        for (const auto& position:boundaries.positions) candidates.suggest(position);
        for (const auto& position:candidates.positions) {
            auto offset=gap(cursor.value,position);
            if ((!unit && !reduce_mod(bounds.resolve(offset),magnitude).empty()) ||
                !nonnegative(offset,Phase::Entry,nullptr) ||
                !nonnegative(sub(gap(position,cursor.stop),number(1)),Phase::Entry,nullptr)) continue;
            try {
                check(position,!identity);
                bounds=saved;
                prefix(position,std::nullopt);
                bounds=saved;
                return {Kind::Order,number(!identity)};
            } catch (const Unsupported&) {
                // Branch assumptions are local. Never refund work or reuse
                // array versions allocated by an unsuccessful attempt.
                bounds=saved;
            }
        }
        throw Unsupported{};
    }
    Symbol call(const Instruction& inst,const State& caller,Phase phase,const Symbol* guard,unsigned depth) {
        const auto& callee=module.function(inst.callee);
        if (detail::iteration_core(callee)) return range(callee,inst,caller,phase);
        if (auto kind=range_predicate(module,callee);kind!=RangePredicate::None) {
            need(phase==Phase::Entry && inst.operands.size()==2);
            return quantify(get(caller,inst.operands[0]),get(caller,inst.operands[1]),depth,
                            kind==RangePredicate::All);
        }
        need(depth<32 && (callee.result.is_integer() || proof_list(callee.result) || callee.result.is_array() ||
                          callee.result.is_blob() || callee.result.kind==TypeKind::Bool ||
                          proof_aggregate(callee.result)));
        need(fuel>=callee.parameters.size());
        fuel-=callee.parameters.size();
        State args;
        for (std::size_t i=0;i<callee.parameters.size();++i) {
            const auto& p=callee.parameters[i];
            const auto& arg=get(caller,inst.operands[i]);
            need(p.type.is_integer() || proof_list(p.type) || p.type.is_array() || p.type.is_blob() ||
                 proof_aggregate(p.type));
            args.emplace(p.id,arg);
        }
        if (calls && calls->child==&callee) {
            need(!describing && phase==Phase::Entry && !guard && consumed<calls->descriptions.size());
            const auto& spec=*calls->descriptions[consumed++];
            need(spec.name.starts_with(fn.name+"<call:") &&
                 spec.parameters.size()==fn.parameters.size() && spec.result.is_tuple() &&
                 spec.result.elements.size()==callee.parameters.size()+1 &&
                 spec.result.elements.back()==callee.result);
            State params;
            for (std::size_t i=0;i<spec.parameters.size();++i) {
                need(spec.parameters[i].type==fn.parameters[i].type);
                params.emplace(spec.parameters[i].id,get(inputs,fn.parameters[i].id));
            }
            // The description has independent inputs for the child's result.
            // Substitute it only after proving the actual invocation matches.
            llvm::SaveAndRestore<bool> scope(describing,true);
            auto tuple=invoke(spec,params,phase,guard,depth);
            need(tuple.kind==Kind::Aggregate);
            const auto& fields=nodes.at(tuple.version).fields;
            need(fields.size()==spec.result.elements.size());
            for (std::size_t i=0;i<callee.parameters.size();++i) {
                auto& p=callee.parameters[i];
                need(spec.result.elements[i]==p.type && equal_fields(get(args,p.id),fields[i],phase,guard));
            }
            return fields.back();
        }
        return invoke(callee,args,phase,guard,depth);
    }
    Symbol invoke(const Function& callee,const State& args,Phase phase,const Symbol* guard,unsigned depth) {
        // MIR register IDs are local. Only the argument symbols and
        // facts at the call site cross into this frame.
        llvm::SaveAndRestore<Frame> scope(frame,Frame{&callee,&args,depth+1});
        State locals=args;
        BlockId id=0;
        // A short loop may have a fully determined path at the
        // call site. Follow every MIR step, including the final exit test.
        // Exhausting the visit budget never counts as termination.
        std::map<BlockId,unsigned> visits;
        for (;;) {
            if (++visits[id]>1 && check_paths && phase==Phase::Entry) retry_exact=true;
            need(fuel && visits[id]<=(expand_calls && phase==Phase::Entry?12u:1u));
            --fuel;
            const auto& block=callee.blocks[id];
            if (check_paths && phase==Phase::Entry && block.exit.kind==ExitKind::Branch && !expand_calls && closes_loop(id)) {
                retry_exact=true;
                std::vector<LoopExit> exits;
                llvm::SaveAndRestore<std::vector<LoopExit>*> collect(pending,&exits);
                llvm::SaveAndRestore<unsigned> index(iteration,next_fresh());
                ++fresh_serial;
                loop(block,locals);
                // Only a unique continuation may supply facts to the caller.
                // Never choose a favorable return from multiple loop exits.
                need(exits.size()==1);
                auto& exit=exits.front();
                bounds=std::move(exit.facts);
                locals=std::move(exit.state);
                id=exit.target;
                continue;
            }
            execute(block.instructions,locals,phase,guard);
            const auto& exit=block.exit;
            if (exit.kind==ExitKind::Return)
                return get(locals,*exit.value);
            need(exit.kind==ExitKind::Jump || exit.kind==ExitKind::Branch);
            // Unknown branch outcomes must fail induction, even when
            // both sample iterations happened to take the same edge.
            bool take_false=exit.kind==ExitKind::Branch && !decide(get(locals,*exit.value),phase,guard);
            const auto& edge=exit.edges[take_false?1:0];
            locals=bind(callee,args,edge,locals);
            id=edge.target;
        }
    }
    // A positive constant divisor preserves the machine type. Variable
    // coefficients must divide exactly, only the constant is rounded.
    std::optional<Poly> floor_polynomial(const Poly& lhs,const Poly& rhs) {
        need(rhs.size()==1 && rhs.begin()->first.empty());
        const auto& divisor=rhs.begin()->second;
        need(divisor.isStrictlyPositive() && !divisor[0]);
        Poly result;
        for (const auto& [key,v]:lhs) {
            need(fuel);
            --fuel;
            if (!key.empty() && !v.srem(divisor).isZero()) return {};
            auto q=floor_div(v,divisor);
            need(q.isSignedIntN(width-1));
            if (!q.isZero()) result.emplace(key,q.shl(1));
        }
        return result;
    }
    unsigned fresh_serial=0;
    unsigned next_fresh() const {
        return fn.parameters.size()+3+max_predicate_depth+fresh_serial;
    }
    Poly fresh_integer() {
        auto id=next_fresh();
        ++fresh_serial;
        return variable(id);
    }
    static bool depends_on_local(const Poly& p,unsigned first) {
        for (const auto& [key,coefficient]:p)
            if (std::any_of(key.begin(),key.end(),[&](unsigned id){return id>=first;})) return true;
        return false;
    }
    // A verified ConvertExact to a fixed integer preserves the value.
    // Give repeated reads of the same input cell one mathematical integer.
    // A loop-local position, residue or opaque update cannot name that cell.
    struct InputCell {unsigned version; Poly position,value;};
    std::vector<InputCell> input_cells;
    // A length read from an immutable input can itself locate another
    // input cell. Admit parameters, interned cells and exact shifts of
    // stable values, never iteration variables or arbitrary witnesses.
    std::set<unsigned> stable_index_ids;
    bool stable_position(const Poly& position) const {
        for (const auto& [key,coefficient]:position)
            for (unsigned id:key)
                if (id>=fn.parameters.size() && !stable_index_ids.contains(id)) return false;
        return true;
    }
    bool can_widen(const Symbol& source) const {
        return source.kind==Kind::Integer ||
            (source.kind==Kind::Interval && !source.residue && stable_position(source.position) &&
             std::any_of(inputs.begin(),inputs.end(),[&](const auto& entry) {
                 return entry.second.kind==Kind::Array && entry.second.version==source.version;
             }));
    }
    Symbol widen(const Symbol& source) {
        if (source.kind==Kind::Integer) return source;
        need(can_widen(source));
        auto it=std::find_if(input_cells.begin(),input_cells.end(),[&](const InputCell& cell) {
            return cell.version==source.version && cell.position==source.position;
        });
        if (it==input_cells.end()) {
            stable_index_ids.insert(next_fresh());
            input_cells.push_back({source.version,source.position,fresh_integer()});
            it=std::prev(input_cells.end());
        }
        // Branches restore their own bounds. Only the identity is shared.
        bounds.assume(sub(it->value,source.value),fuel);
        bounds.assume(sub(source.stop,it->value),fuel);
        return {Kind::Integer,it->value};
    }
    // Register IDs are unique only within a verified function. Byte
    // writes get their width from the operand, not the Bytes result.
    std::map<const Function*,std::map<Reg,const Type*>> operand_types;
    const Type& operand_type(const Function& owner,Reg id) {
        auto [it,inserted]=operand_types.try_emplace(&owner);
        if (inserted) {
            auto record=[&](const Binding& b) {
                need(fuel);
                --fuel;
                it->second.emplace(b.id,&b.type);
            };
            for (const auto& p:owner.parameters) record(p);
            for (const auto& block:owner.blocks) {
                for (const auto& p:block.parameters) record(p);
                for (const auto& inst:block.instructions) record(inst.result);
            }
        }
        return *it->second.at(id);
    }
    struct Encoding {const Type* type; bool big; Poly value;};
    std::map<unsigned,Encoding> encodings;
    struct Decoded {Encoding field; Slice input;};
    std::map<unsigned,Decoded> decoded_fields;
    // Each input list defines an immutable byte sequence per order.
    // These are symbolic views only. A real join checks its own size.
    struct ListInput {Type element;Poly count;};
    std::map<unsigned,ListInput> list_inputs;
    // A flat record input has one immutable integer column per field.
    // Columns share row positions but never share identities, even for
    // adjacent fields of the same type.
    std::map<unsigned,std::vector<unsigned>> columns;
    std::map<unsigned,unsigned> column_owner;
    // A decoded row has an absolute byte position and an ordered sequence
    // of word views. Its stride is measured in bytes, unlike input records.
    using Words=std::vector<std::pair<unsigned,unsigned>>;
    std::map<Words,unsigned> decoded_rows;
    std::map<unsigned,Words> row_words;
    std::map<unsigned,std::pair<unsigned,unsigned>> word_source;
    Symbol indexed_item(const Symbol& list,const Poly& index) {
        Symbol item{Kind::OpaqueItem,{},{},list.stride,list.version,list_position(list,index)};
        if (auto row=row_words.find(list.version);row!=row_words.end()) {
            Node node{0,{}};
            for (auto [id,bytes]:row->second) {
                need(fuel);
                --fuel;
                item.version=id;
                item.stride=bytes==1?Poly{}:number(bytes);
                node.fields.push_back(item);
                item.position=add(item.position,number(bytes));
            }
            nodes.emplace(++serial,std::move(node));
            return {Kind::Aggregate,{},{},{},serial};
        }
        auto it=columns.find(list.version);
        if (it==columns.end()) return item;
        Node node{0,{}};
        for (auto column:it->second) {
            need(fuel);
            --fuel;
            item.version=column;
            node.fields.push_back(item);
        }
        nodes.emplace(++serial,std::move(node));
        return {Kind::Aggregate,{},{},{},serial};
    }
    Symbol appended_item(const Symbol& value) {
        if (value.kind!=Kind::Aggregate) return list_item(value);
        const auto& fields=nodes.at(value.version).fields;
        if (fields.empty()) return value;
        if (auto first=word_source.find(fields.front().version);first!=word_source.end()) {
            Words words;
            unsigned width=0;
            for (const auto& field:fields) {
                need(fuel);
                --fuel;
                auto it=word_source.find(field.version);
                if (field.kind!=Kind::OpaqueItem || it==word_source.end() ||
                    it->second.first!=first->second.first ||
                    field.position!=add(fields.front().position,number(width))) return value;
                words.emplace_back(field.version,it->second.second);
                width+=it->second.second;
            }
            auto& id=decoded_rows[words];
            if (!id) {
                id=++serial;
                row_words.emplace(id,std::move(words));
            }
            return {Kind::OpaqueItem,{},{},number(width),id,fields.front().position};
        }
        auto owner=column_owner.find(fields.front().version);
        if (owner==column_owner.end()) return value;
        const auto& ids=columns.at(owner->second);
        if (fields.size()!=ids.size()) return value;
        auto item=fields.front();
        for (std::size_t i=0;i<ids.size();++i) {
            need(fuel);
            --fuel;
            item.version=ids[i];
            if (item.kind!=Kind::OpaqueItem || item!=fields[i]) return value;
        }
        item.version=owner->second;
        return item;
    }
    std::map<std::pair<unsigned,bool>,unsigned> list_orders;
    std::map<unsigned,std::pair<unsigned,bool>> serialized;
    // Includes views and frames containing one or more serialized lists.
    std::set<unsigned> list_buffers;
    // A row consists of complete column words at the same row index.
    // Key by ordered byte views, preserving widths, signedness and byte order.
    struct RowBytes {std::vector<unsigned> sources;unsigned width;};
    std::map<std::vector<unsigned>,unsigned> row_orders;
    std::map<unsigned,RowBytes> row_bytes;
    std::optional<Symbol> interleave(const std::vector<Symbol>& parts,Phase phase,const Symbol* guard) {
        if (parts.size()<2 || parts.size()>16) return {};
        unsigned owner=0,total=0;
        Poly row;
        std::vector<unsigned> sources;
        for (const auto& part:parts) {
            if (part.kind!=Kind::Array || !list_buffers.contains(part.version)) return {};
            auto view=origin(part,phase,guard);
            auto it=serialized.find(view.source);
            if (it==serialized.end() || view.step!=number(1)) return {};
            auto column=it->second.first;
            auto parent=column_owner.find(column);
            if (parent==column_owner.end()) return {};
            const auto bytes=list_inputs.at(column).element.bits/8;
            auto stride=number(bytes);
            if (part.value!=stride) return {};
            if (!owner) {
                auto i=floor_polynomial(view.first,stride);
                if (!i) return {};
                row=*i;
                owner=parent->second;
            }
            if (owner!=parent->second || view.first!=mul(row,stride)) return {};
            sources.push_back(view.source);
            total+=bytes;
        }
        auto& id=row_orders[sources];
        auto stride=number(total);
        if (!id) {
            id=++serial;
            row_bytes.emplace(id,RowBytes{std::move(sources),total});
            list_buffers.insert(id);
            byte_inputs.emplace(id,mul(list_inputs.at(columns.at(owner).front()).count,stride));
        }
        return view_result({id,byte_inputs.at(id),mul(row,stride),number(1)},stride);
    }
    Symbol write_integer(const Type& type,const Symbol& source,bool big) {
        need(type.is_fixed_integer() && type.bits<=width-8);
        const unsigned count=(type.bits+7)/8;
        if (source.kind==Kind::OpaqueItem) {
            if (auto it=list_inputs.find(source.version);it!=list_inputs.end()) {
                need(type.bits%8==0 && type==it->second.element);
                auto key=std::pair{source.version,big && count>1};
                auto& input=list_orders[key];
                if (!input) {
                    input=++serial;
                    serialized.emplace(input,key);
                    list_buffers.insert(input);
                    byte_inputs.emplace(input,mul(it->second.count,number(count)));
                }
                auto first=mul(source.position,number(count));
                return view_result({input,byte_inputs.at(input),std::move(first),number(1)},number(count));
            }
            // Recover only byte-aligned words from an immutable input.
            // List slicing may change the distance between words, never
            // the significance of the bytes inside an individual word.
            for (const auto& [key,version]:word_views) {
                need(fuel);
                --fuel;
                if (version!=source.version) continue;
                auto [input,bits,is_signed,order]=key;
                need(bits==type.bits && is_signed==type.is_signed());
                bool reverse=count>1 && order!=big;
                auto first=reverse?add(source.position,number(count-1)):source.position;
                return view_result({input,byte_inputs.at(input),std::move(first),number(reverse?-1:1)},number(count));
            }
            throw Unsupported{};
        }
        auto value=widen(source);
        // A successful read already checked the complete representation,
        // including padding. Reversing byte order reverses the input view.
        for (auto id:bounds.decoded) {
            need(fuel);
            --fuel;
            const auto& [field,input]=decoded_fields.at(id);
            if (*field.type!=type || field.value!=value.value) continue;
            auto view=input;
            if (field.big!=big) {
                view.first=add(view.first,number(count-1));
                view.step=number(-1);
            }
            return view_result(std::move(view),number(count));
        }
        Symbol result{Kind::Array,number(count),{},{},++serial};
        if (type==Type::natural(8)) {
            initial[result.version].push_back({0,1,std::move(value.value)});
        } else if (value.value.empty() || (value.value.size()==1 && value.value.begin()->first.empty())) {
            // Constants also support literal comparisons and partial reads.
            Int bits(width,0);
            if (!value.value.empty()) {
                const auto& v=value.value.begin()->second;
                need(!v[0]);
                bits=v.ashr(1);
            }
            auto& runs=initial[result.version];
            for (unsigned i=0;i<count;++i) {
                auto shift=8*(big?count-1-i:i);
                runs.push_back({i,i+1,number(bits.extractBitsAsZExtValue(8,shift))});
            }
        } else encodings.emplace(result.version,Encoding{&type,big,std::move(value.value)});
        return result;
    }
    // A word view has a distinct identity for each immutable input,
    // width, signedness and byte order. Positions and strides are bytes.
    std::map<unsigned,Poly> byte_inputs;
    std::map<std::tuple<unsigned,unsigned,bool,bool>,unsigned> word_views;
    bool track_words=false;
    Symbol word_item(unsigned source,const Type& type,bool big,const Poly& offset) {
        need(byte_inputs.contains(source) && type.bits%8==0);
        if (auto it=row_bytes.find(source);it!=row_bytes.end()) {
            auto stride=number(it->second.width);
            auto row=floor_polynomial(offset,stride);
            if (row) {
                auto local=sub(offset,mul(*row,stride));
                for (auto id:it->second.sources) {
                    const auto [column,order]=serialized.at(id);
                    const auto& field=list_inputs.at(column).element;
                    if (local.empty() && type==field && order==(big && type.bits>8))
                        return {Kind::OpaqueItem,{},{},{},column,std::move(*row)};
                    local=sub(local,number(field.bits/8));
                }
            }
        }
        if (auto it=serialized.find(source);it!=serialized.end()) {
            auto [list,order]=it->second;
            if (type==list_inputs.at(list).element && order==(big && type.bits>8)) {
                auto stride=number(type.bits/8);
                auto index=floor_polynomial(offset,stride);
                // floor_polynomial rounds the constant coefficient. A read
                // straddling neighboring items must not recover either one.
                if (index && mul(*index,stride)==offset)
                    return {Kind::OpaqueItem,{},{},{},list,std::move(*index)};
            }
        }
        auto& version=word_views[{source,type.bits,type.is_signed(),big && type.bits>8}];
        if (!version) {
            version=++serial;
            word_source.emplace(version,std::pair{source,type.bits/8});
        }
        return {Kind::OpaqueItem,{},{},type.bits==8?Poly{}:number(type.bits/8),version,offset};
    }
    Symbol list_item(const Symbol& value) {
        if (value.kind==Kind::Interval && !value.residue && byte_inputs.contains(value.version))
            return word_item(value.version,Type::natural(8),true,value.position);
        return value;
    }
    // Direction can influence the symbolic result only through this
    // accessor. Reads rejected by the length guard never inspect it.
    bool big_endian(const Instruction& inst) {
        if (observed) observed->byte_order.insert(&inst);
        return inst.op==Op::ReadBE || inst.op==Op::WriteBE;
    }
    // Found and Absent are decided options. An order/equality instead
    // requests an entry-path split before the read can be evaluated.
    Symbol read_integer(const Instruction& inst,const State& state,const Symbol& data,
                        Phase phase,const Symbol* guard) {
        need(data.kind==Kind::Array && integer_option(inst.result.type));
        const auto& type=inst.result.type.type_arguments.front();
        need(type.bits<=width-8);
        const unsigned count=(type.bits+7)/8;
        const bool at=inst.operands.size()==2;
        auto offset=at?integer(get(state,inst.operands[1])):Poly{};
        auto spare=sub(sub(data.value,offset),number(count));
        auto holds=[&](const Poly& p){return nonnegative(p,phase,guard);};
        // Whole-buffer reads require an exact length. Offset reads allow
        // a suffix, and an offset beyond the end simply produces None.
        const bool fits=holds(spare);
        if ((!fits && holds(sub(number(-1),spare))) || (!at && holds(sub(spare,number(1)))))
            return {Kind::Absent,{}};
        need(holds(offset));
        if (!fits || (!at && !holds(sub({},spare))))
            return at?Symbol{Kind::Order,add(spare,number(1))}:Symbol{Kind::Equality,spare};
        const bool big=big_endian(inst);
        if (list_buffers.contains(data.version) && type.bits%8==0) {
            // Trace the entire read through slices and concatenations.
            // A prefix can itself end in the middle of a word.
            auto view=origin_range({data.version,data.value,offset,number(1)},number(count),phase,guard);
            if ((serialized.contains(view.source) || row_bytes.contains(view.source)) && view.step==number(1)) {
                // A preceding variable-width list can leave a symbolic
                // displacement (declared count minus actual length). Drop
                // it only if the current path proves the aligned offset.
                if (serialized.contains(view.source) && !floor_polynomial(view.first,number(count))) {
                    auto aligned=view.first;
                    std::erase_if(aligned,[&](const auto& term) {
                        return !term.first.empty() && std::all_of(term.first.begin(),term.first.end(),
                            [&](unsigned id){return id<fn.parameters.size() || stable_index_ids.contains(id);});
                    });
                    if (same_position(aligned,view.first,phase,guard)) view.first=std::move(aligned);
                }
                auto word=word_item(view.source,type,big,view.first);
                word.kind=Kind::OpaqueSome;
                return word;
            }
        }
        // A byte-aligned word has no invalid padding. At a changing loop
        // position we can prove presence without assigning it a stable value.
        if (type.bits%8==0 && ((track_words && phase==Phase::Body) || !stable_position(offset)) &&
            byte_inputs.contains(data.version)) {
            auto word=word_item(data.version,type,big,offset);
            word.kind=Kind::OpaqueSome;
            return word;
        }
        if (phase==Phase::Body && type.bits%8==0 && !stable_position(offset))
            return {Kind::OpaqueSome,{}};
        Poly bits,leading;
        unsigned encoded=0;
        for (unsigned i=0;i<count;++i) {
            unsigned pos=big?i:count-1-i;
            Symbol index{Kind::Integer,add(offset,number(pos))};
            auto cell=read(data.version,index,Type::natural(8),phase,guard);
            // Follow every byte through joins and views. The inverse
            // requires one source version and every significance intact.
            if (!i && encodings.contains(cell.version)) encoded=cell.version;
            if (encoded) {
                const auto& field=encodings.at(encoded);
                need(cell.kind==Kind::Interval && cell.version==encoded && !cell.residue &&
                     *field.type==type && same_position(cell.position,number(field.big?i:count-1-i),phase,guard));
            } else {
                auto byte=widen(cell);
                if (!i) leading=integer(byte);
                auto weight=constant(Int::getOneBitSet(width,8*(count-1-i)));
                bits=add(std::move(bits),mul(integer(byte),weight));
            }
        }
        if (encoded) return {Kind::Found,encodings.at(encoded).value};
        // For a whole signed word the leading bit is the exact quotient
        // of the high byte by 128. No padding can fail and independent
        // signs need not multiply the number of entry paths.
        if (type.is_signed() && type.bits%8==0 && phase==Phase::Entry) {
            auto sign=split_bits(leading,7,8,phase,guard).first;
            bits=sub(bits,mul(sign,constant(Int::getOneBitSet(width,type.bits))));
        } else if (type.is_signed() || type.bits%8) {
            unsigned used=type.bits-8*(count-1);
            int limit=1<<(used-type.is_signed());
            auto high=number(limit-1);
            if (!holds(sub(high,leading))) {
                auto above=sub(leading,high);
                if (!holds(sub(above,number(1)))) return {Kind::Order,std::move(above)};
                if (!type.is_signed()) return {Kind::Absent,{}};
                auto gap=sub(leading,number(256-limit));
                if (holds(sub(number(-1),gap))) return {Kind::Absent,{}};
                if (!holds(gap)) return {Kind::Order,add(gap,number(1))};
                bits=sub(bits,constant(Int::getOneBitSet(width,count*8)));
            }
        }
        // Never carry a guessed loop position or a failed padding check
        // into a later encoding. Only remember immutable input ranges.
        if (phase==Phase::Entry && !depends_on_local(offset,fn.parameters.size()) &&
            std::any_of(inputs.begin(),inputs.end(),[&](const auto& entry) {
                return entry.second.kind==Kind::Array && entry.second.version==data.version;
            })) {
            decoded_fields.emplace(++serial,Decoded{{&type,big,bits},
                                                    {data.version,data.value,offset,number(1)}});
            bounds.decoded.push_back(serial);
        }
        return {Kind::Found,std::move(bits)};
    }
    // For distance >= 0 and a positive constant step, count is the
    // unique integer satisfying 0 <= step*count - distance < step.
    Poly trip_count(const Poly& distance,const Poly& step,bool symbolic) {
        auto rounded=add(distance,sub(step,number(1)));
        if (auto exact=floor_polynomial(rounded,step)) return *exact;
        need(symbolic);
        auto count=fresh_integer();
        auto excess=sub(mul(step,count),distance);
        try {
            bounds.assume(count,fuel);
            bounds.assume(excess,fuel);
            bounds.assume(sub(sub(step,number(1)),excess),fuel);
        } catch (const Excluded&) {throw Unsupported{};}
        bounds.counts.push_back(count);
        return count;
    }
    // Mirror sequence::plan. Both explicit bounds are checked before
    // testing emptiness. Only an omitted reverse stop may denote -1.
    Poly list_position(const Symbol& list,const Poly& index) {
        return add(list.position,list.stride.empty()?index:mul(index,list.stride));
    }
    struct Selection {Slice view;Poly distance,magnitude;bool list=false;};
    Selection selection(const Instruction& inst,const State& state,Phase phase,const Symbol* guard) {
        const bool list=proof_list(inst.result.type);
        need(list || inst.result.type.kind==TypeKind::Bytes);
        const auto& source=get(state,inst.operands[0]);
        need(source.kind==(list?Kind::List:Kind::Array));
        auto mask=*inst.index;
        unsigned next=1;
        auto bound=[&]() {return integer(get(state,inst.operands[next++]));};
        Poly first,stop;
        if (mask&1) first=bound();
        if (mask&2) stop=bound();
        auto step=mask&4?bounds.resolve(bound()):number(1);
        need(step.size()==1 && step.begin()->first.empty() && !step.begin()->second[0]);
        auto stride=step.begin()->second.ashr(1);
        bool reverse=stride.isNegative();
        auto limit=Int::getSignedMaxValue(64).sext(width);
        if (stride.sgt(limit)) stride=limit;
        if (stride.slt(-limit)) stride=-limit;
        need(!stride.isZero());
        auto valid=[&](const Poly& p){return nonnegative(p,phase,guard);};
        if (mask&1) {
            need(valid(first));
            auto room=sub(source.value,first);
            need(valid(reverse?sub(room,number(1)):room));
        } else if (reverse) first=sub(source.value,number(1));
        if (mask&2) need(valid(stop) && valid(sub(source.value,stop)));
        else stop=reverse?number(-1):source.value;
        auto distance=reverse?sub(first,stop):sub(stop,first);
        auto step_size=constant(stride);
        if (list && source.version) {
            first=list_position(source,first);
            if (!source.stride.empty()) step_size=mul(step_size,source.stride);
        }
        return {{source.version,source.value,std::move(first),std::move(step_size)},
                std::move(distance),constant(stride.abs()),list};
    }
    Symbol view_result(Slice view,Poly count) {
        if (count==view.extent && (count.empty() || (view.first.empty() && view.step==number(1))))
            return {Kind::Array,std::move(count),{},{},view.source};
        view.count=count;
        ++serial;
        if (list_buffers.contains(view.source)) list_buffers.insert(serial);
        slices.emplace(serial,std::move(view));
        return {Kind::Array,std::move(count),{},{},serial};
    }
    void compose(Slice& view,const Slice& parent) {
        view.first=add(parent.first,mul(view.first,parent.step));
        view.step=mul(view.step,parent.step);
        view.source=parent.source;
        view.extent=parent.extent;
    }
    Symbol slice(Selection plan,bool forward,bool symbolic) {
        auto count=forward?trip_count(plan.distance,plan.magnitude,symbolic):Poly{};
        // Check bounds against the immediate input before flattening.
        auto& view=plan.view;
        if (plan.list) {
            if (!view.source) return {Kind::List,std::move(count)};
            if (view.step==number(1)) view.step.clear();
            return {Kind::List,std::move(count),{},std::move(view.step),view.source,std::move(view.first)};
        }
        if (auto it=slices.find(view.source);it!=slices.end()) compose(view,it->second);
        return view_result(std::move(view),std::move(count));
    }
    Symbol concatenate(const Symbol& a,const Symbol& b,Phase phase,const Symbol* guard) {
        need(a.kind==Kind::Array && b.kind==Kind::Array);
        auto size=add(a.value,b.value);
        need(nonnegative(sub(constant(Int::getSignedMaxValue(64)),size),phase,guard));
        if (same_position(a.value,{},phase,guard)) return b;
        if (same_position(b.value,{},phase,guard)) return a;
        auto left=slices.find(a.version),right=slices.find(b.version);
        if (left!=slices.end() && right!=slices.end()) {
            const auto& x=left->second;
            const auto& y=right->second;
            // Adjacency is in source coordinates, including reversed
            // and strided selections. Equal lengths alone prove nothing.
            if (x.source==y.source && x.step==y.step &&
                same_position(add(x.first,mul(a.value,x.step)),y.first,phase,guard))
                return view_result(x,std::move(size));
        }
        Write append{a.version,{Kind::Integer,a.value},{Kind::Element,{}}};
        append.length=b.value;
        append.suffix=b.version;
        writes.emplace(++serial,std::move(append));
        if (list_buffers.contains(a.version) || list_buffers.contains(b.version)) list_buffers.insert(serial);
        return {Kind::Array,std::move(size),{},{},serial};
    }
    // Project a selection through a join only if all its positions lie
    // on one side. Preserve the join itself for later reconstruction.
    Slice origin(const Symbol& value,Phase phase,const Symbol* guard) {
        return origin_range({value.version,value.value,{},number(1)},value.value,phase,guard);
    }
    Slice origin_range(Slice view,const Poly& size,Phase phase,const Symbol* guard) {
        for (;;) {
            need(fuel);
            --fuel;
            if (auto it=slices.find(view.source);it!=slices.end()) {
                compose(view,it->second);
                continue;
            }
            auto it=writes.find(view.source);
            if (it==writes.end() || !it->second.suffix) return view;
            const auto& join=it->second;
            const auto& cut=join.index.value;
            auto last=add(view.first,mul(sub(size,number(1)),view.step));
            bool reverse=view.step.begin()->second.isNegative();
            const auto& low=reverse?last:view.first;
            const auto& high=reverse?view.first:last;
            if (nonnegative(sub(low,cut),phase,guard)) {
                view.first=sub(view.first,cut);
                view.source=join.suffix;
                view.extent=*join.length;
            } else if (nonnegative(sub(sub(cut,high),number(1)),phase,guard)) {
                view.source=join.previous;
                view.extent=cut;
            } else return view;
        }
    }
    struct Utf8View { Symbol bytes; std::optional<Poly> error; };
    std::vector<Utf8View> utf8_views;
    Symbol variant(unsigned tag,Symbol field) {
        nodes.emplace(++serial,Node{tag,{std::move(field)}});
        return {Kind::Variant,{},{},{},serial};
    }
    std::optional<Symbol> decode_utf8(const Symbol& data,Phase phase,const Symbol* guard) {
        need(data.kind==Kind::Array);
        auto invalid=[&](Poly offset) {
            return variant(1,variant(0,{Kind::Integer,std::move(offset)}));
        };
        if (auto it=byte_literals.find(data.version);it!=byte_literals.end()) {
            auto error=it->second->data.scan().error;
            if (error) return invalid(constant(Int(width,*error)));
            return variant(0,data);
        }
        if (same_position(data.value,{},phase,guard)) return variant(0,data);
        for (const auto& view:utf8_views) {
            need(fuel);
            --fuel;
            if (same_sequence(data,view.bytes,phase,guard))
                return view.error?invalid(*view.error):variant(0,data);
        }
        return {};
    }
    bool same_sequence(const Symbol& a,const Symbol& b,Phase phase,const Symbol* guard) {
        if (!same_position(a.value,b.value,phase,guard)) return false;
        if (same_position(a.value,{},phase,guard)) return true;
        if (effective_version(a.version,phase,guard)==effective_version(b.version,phase,guard)) return true;
        // A successful dynamic test equates exactly the matched region
        // with that particular immutable pattern, in the same byte order.
        for (auto id:bounds.regions) {
            need(fuel);
            --fuel;
            const auto& test=tests.at(id);
            if (!test.pattern) continue;
            auto region=[&](const Symbol& part,const Symbol& pattern) {
                if (pattern.version!=test.pattern) return false;
                if (part.version==test.source) return true; // Equal lengths above.
                auto it=slices.find(part.version);
                return it!=slices.end() && it->second.source==test.source &&
                       it->second.step==number(1) && same_position(it->second.first,test.start,phase,guard);
            };
            if (region(a,b) || region(b,a)) return true;
        }
        // A generated decoder binds its magic bytes to a local before
        // comparing them to a slice. Length equality was established above.
        if (auto it=byte_literals.find(b.version);it!=byte_literals.end())
            return literal_match(a,{},it->second->data.bytes(),phase,guard)==true;
        if (auto it=byte_literals.find(a.version);it!=byte_literals.end())
            return literal_match(b,{},it->second->data.bytes(),phase,guard)==true;
        auto x=origin(a,phase,guard),y=origin(b,phase,guard);
        if (x.source!=y.source && encodings.contains(x.source) && encodings.contains(y.source)) {
            const auto& left=encodings.at(x.source);
            const auto& right=encodings.at(y.source);
            if (*left.type!=*right.type || !same_position(left.value,right.value,phase,guard)) return false;
            if (left.big!=right.big) {
                y.first=sub(number((right.type->bits-1)/8),y.first);
                y.step=sub({},y.step);
            }
            y.source=x.source;
        }
        return x.source==y.source && same_position(x.first,y.first,phase,guard) &&
               (x.step==y.step || same_position(a.value,number(1),phase,guard));
    }
    // Caller has established that the complete pattern fits. An unknown
    // byte cannot prove equality, but a later mismatch can still refute it.
    std::optional<bool> literal_match(const Symbol& a,const Poly& start,std::string_view literal,
                                      Phase phase,const Symbol* guard) {
        bool known=true;
        std::size_t i=0;
        for (unsigned char byte:literal) {
            need(fuel);
            --fuel;
            auto pos=add(start,constant(Int(width,i++)));
            auto cell=read(a.version,{Kind::Integer,std::move(pos)},Type::natural(8),phase,guard);
            if (cell.kind!=Kind::Integer) {known=false;continue;}
            auto delta=sub(cell.value,number(byte));
            if (same_position(delta,{},phase,guard)) continue;
            if (excludes_zero(delta) || nonnegative(sub(delta,number(1)),phase,guard) ||
                nonnegative(sub(number(-1),delta),phase,guard)) return false;
            known=false;
        }
        if (!known) return {};
        return true;
    }
    bool contiguous_part(unsigned whole,unsigned part) {
        if (whole==part) return true;
        auto it=slices.find(part);
        if (it==slices.end() || it->second.step!=number(1)) return false;
        const auto& inner=it->second;
        if (inner.source==whole) return true;
        auto parent=slices.find(whole);
        if (parent==slices.end()) return false;
        const auto& outer=parent->second;
        return outer.source==inner.source && outer.step==number(1) &&
               bounds.implies(sub(inner.first,outer.first)) &&
               bounds.implies(sub(add(outer.first,outer.count),add(inner.first,inner.count)));
    }
    bool includes_literal(std::string_view data,std::string_view pattern) {
        if (pattern.size()>data.size() || data.size()>fuel || pattern.size()>fuel-data.size()) return false;
        fuel-=data.size()+pattern.size();
        return sequence::find_bytes(data,pattern,0).has_value();
    }
    // Absence passes to contiguous subranges and rules out any marker
    // containing the excluded bytes. A strided view can create new matches.
    bool missing(unsigned version,std::string_view bytes) {
        for (auto [id,matched]:bounds.searches) {
            const auto& test=tests.at(id);
            if (!matched && test.literal && contiguous_part(test.source,version) &&
                includes_literal(bytes,test.literal->data.bytes())) return true;
        }
        return false;
    }
    // A caller and a generated reader can evaluate the same slice twice.
    // Reuse a match only for identical immutable coordinates or byte literals.
    bool same_byte_view(unsigned a,unsigned b) {
        if (a==b) return true;
        auto left=slices.find(a),right=slices.find(b);
        if (left!=slices.end() && right!=slices.end()) {
            const auto& x=left->second;
            const auto& y=right->second;
            return x.source==y.source && x.first==y.first && x.step==y.step && x.count==y.count &&
                   stable_position(x.first) && stable_position(x.step) && stable_position(x.count);
        }
        auto x=byte_literals.find(a),y=byte_literals.find(b);
        if (x==byte_literals.end() || y==byte_literals.end()) return false;
        auto n=x->second->data.size();
        if (n>fuel || n!=y->second->data.size()) return false;
        fuel-=n;
        return x->second->data.bytes()==y->second->data.bytes();
    }
    std::optional<bool> literal_edge(const Symbol& a,std::string_view literal,bool suffix,
                                     Phase phase,const Symbol* guard) {
        if (missing(a.version,literal)) return false;
        auto gap=sub(a.value,constant(Int(width,literal.size())));
        if (nonnegative(sub(number(-1),gap),phase,guard)) return false;
        for (auto [id,matched]:bounds.matches) {
            const auto& test=tests.at(id);
            if (test.suffix!=suffix || !same_byte_view(test.source,a.version)) continue;
            if (!test.literal) continue;
            // A longer match implies every shorter matching marker on
            // this side. A failed shorter test excludes its extensions.
            std::string_view prior=test.literal->data.bytes(),current=literal;
            auto common=std::min(prior.size(),current.size());
            if (common>fuel) continue;
            fuel-=common;
            auto edge=[&](std::string_view bytes) {
                return bytes.substr(suffix?bytes.size()-common:0,common);
            };
            bool agree=edge(prior)==edge(current);
            if (matched && (!agree || current.size()<=prior.size())) return agree;
            if (!matched && agree && current.size()>=prior.size()) return false;
        }
        if (!nonnegative(gap,phase,guard)) return {};
        return literal_match(a,suffix?gap:Poly{},literal,phase,guard);
    }
    std::optional<Symbol> search(const Symbol& a,const Symbol* pattern,const Value* literal,
                                  Op mode,const Poly& n,Phase phase,const Symbol* guard,
                                  unsigned depth=0) {
        need(fuel && depth<64);
        --fuel;
        bool exact=mode!=Op::ContainsText,reverse=mode==Op::RFindBytes;
        Symbol absent{Kind::Absent,{}},first{Kind::Found,{}};
        auto gap=sub(a.value,n);
        if (nonnegative(sub(number(-1),gap),phase,guard)) return absent;
        if (literal && missing(a.version,literal->data.bytes())) return absent;
        auto witnessed=[&](const PatternTest& test) {
            return contiguous_part(a.version,test.source) &&
                   ((pattern && test.pattern && contiguous_part(test.pattern,pattern->version)) ||
                    (literal && test.literal && includes_literal(test.literal->data.bytes(),literal->data.bytes())));
        };
        for (auto [id,matched]:bounds.searches) {
            const auto& test=tests.at(id);
            if (!exact && matched && witnessed(test)) return first;
            if (!matched && pattern && test.pattern && contiguous_part(test.source,a.version) &&
                contiguous_part(pattern->version,test.pattern)) return absent;
        }
        for (auto [id,matched]:bounds.matches) {
            const auto& test=tests.at(id);
            if (!matched) continue;
            if (!exact && witnessed(test)) return first;
            if (pattern && test.source==a.version && test.pattern==pattern->version && test.suffix==reverse)
                return Symbol{Kind::Found,test.start};
        }
        if (pattern && ((!exact && contiguous_part(a.version,pattern->version)) ||
                        same_sequence(a,*pattern,phase,guard))) return first;
        auto it=writes.find(a.version);
        if (it!=writes.end() && it->second.suffix) {
            const auto& join=it->second;
            Symbol left{Kind::Array,join.index.value,{},{},join.previous};
            Symbol right{Kind::Array,*join.length,{},{},join.suffix};
            // All hits inside the left buffer precede all crossing hits,
            // which precede every hit inside the right buffer. Only an
            // existence query can skip an unresolved earlier candidate.
            auto interior=[&](bool second) {
                auto hit=search(second?right:left,pattern,literal,mode,n,phase,guard,depth+1);
                if (exact && second && hit && hit->kind==Kind::Found)
                    hit->value=add(left.value,hit->value);
                return hit;
            };
            auto leading=interior(reverse);
            if ((leading && leading->kind==Kind::Found) || (exact && !leading)) return leading;
            bool clear=leading.has_value();
            if (!exact) {
                auto trailing=interior(true);
                if (trailing && trailing->kind==Kind::Found) return trailing;
                clear=clear && trailing.has_value();
            }
            if (!literal) return {};
            std::string_view bytes=literal->data.bytes();
            for (std::size_t i=1;i<bytes.size();++i) {
                auto k=reverse?i:bytes.size()-i;
                need(fuel);
                --fuel;
                auto end=literal_edge(left,bytes.substr(0,k),true,phase,guard);
                if (end==false) continue;
                auto begin=literal_edge(right,bytes.substr(k),false,phase,guard);
                if (begin==false) continue;
                if (end==true && begin==true)
                    return Symbol{Kind::Found,sub(left.value,constant(Int(width,k)))};
                if (exact) return {};
                clear=false;
            }
            if (exact) return interior(!reverse);
            if (clear) return absent;
            return {};
        }
        if (!literal) return {};
        const auto& bytes=literal->data.bytes();
        if (auto found=byte_literals.find(a.version);found!=byte_literals.end()) {
            const auto& data=found->second->data.bytes();
            need(data.size()<=fuel && bytes.size()<=fuel-data.size());
            fuel-=data.size()+bytes.size();
            auto pos=reverse?sequence::rfind_bytes(data,bytes,data.size()):sequence::find_bytes(data,bytes,0);
            if (!pos) return absent;
            return Symbol{Kind::Found,constant(Int(width,*pos))};
        }
        auto last=bounds.resolve(gap);
        if (!nonnegative_constant(last)) {
            if (literal_edge(a,bytes,reverse,phase,guard)==true)
                return Symbol{Kind::Found,reverse?gap:Poly{}};
            if (!exact && literal_edge(a,bytes,true,phase,guard)==true) return first;
            return {};
        }
        // A fixed search window can be exhausted, including overlaps.
        std::uint64_t limit=last.empty()?0:last.begin()->second.lshr(1).getLimitedValue();
        need(limit<fuel && (last.empty() || !last.begin()->second[0]));
        bool clear=true;
        for (std::uint64_t i=0;i<=limit;++i) {
            auto pos=constant(Int(width,reverse?limit-i:i));
            auto hit=literal_match(a,pos,bytes,phase,guard);
            if (hit==true) return Symbol{Kind::Found,pos};
            if (exact && !hit) return {};
            if (!hit.has_value()) clear=false;
        }
        if (clear) return absent;
        return {};
    }
    Symbol match_pattern(const Instruction& inst,const State& state,const Symbol& a,Phase phase,const Symbol* guard) {
        need(a.kind==Kind::Array);
        const auto* literal=inst.literal?&*inst.literal:nullptr;
        const auto* pattern=literal?nullptr:&get(state,inst.operands[1]);
        need(literal?literal->type.kind==TypeKind::Bytes:pattern->kind==Kind::Array);
        if (pattern) {
            auto it=byte_literals.find(pattern->version);
            if (it!=byte_literals.end()) literal=it->second;
        }
        bool suffix=inst.op==Op::EndsWith;
        auto n=literal?constant(Int(width,literal->data.size())):pattern->value;
        if (inst.op==Op::FindBytes || inst.op==Op::RFindBytes) {
            bool reverse=inst.op==Op::RFindBytes;
            auto next=inst.literal?1u:2u;
            Poly lo{},hi=a.value;
            if (inst.operands.size()>next) {
                if (!reverse || inst.operands.size()==next+2)
                    lo=integer(get(state,inst.operands[next++]));
                if (inst.operands.size()>next) hi=integer(get(state,inst.operands[next]));
            }
            auto span=sub(hi,lo),tail=sub(a.value,hi);
            if (nonnegative(sub(number(-1),span),phase,guard) ||
                nonnegative(sub(number(-1),tail),phase,guard)) return {Kind::Absent,{}};
            need(nonnegative(span,phase,guard) && nonnegative(tail,phase,guard));
            if (same_position(n,{},phase,guard)) return {Kind::Found,reverse?hi:lo};
            auto window=slice({{a.version,a.value,lo,number(1)},span,number(1)},true,false);
            auto result=search(window,pattern,literal,inst.op,n,phase,guard);
            if (result) {
                if (result->kind==Kind::Found) result->value=add(lo,result->value);
                return *result;
            }
            // The window determines presence. Only the Some path gets
            // an absolute position and a matched region in the receiver.
            need(phase==Phase::Entry || phase==Phase::Body);
            auto presence=search(window,pattern,literal,Op::ContainsText,n,phase,guard);
            if (presence && presence->kind==Kind::Absent) return {Kind::Absent,{}};
            unsigned tag=pattern?pattern->version:0;
            auto pos=fresh_integer();
            auto region=++serial;
            tests.emplace(region,PatternTest{a.version,tag,false,literal,pos,n});
            auto id=++serial;
            tests.emplace(id,PatternTest{window.version,tag,false,literal,{},n,true});
            Location loc{region,lo,sub(hi,n),presence.has_value()};
            if (nonnegative(sub(n,number(1)),phase,guard)) {
                // A competing hit could overlap this one. Exclude all
                // earlier starts (later for rfind), not just disjoint hits.
                auto begin=reverse?add(pos,number(1)):lo;
                auto end=reverse?hi:sub(add(pos,n),number(1));
                auto clear=slice({{a.version,a.value,begin,number(1)},sub(end,begin),number(1)},true,false);
                loc.excluded=++serial;
                tests.emplace(loc.excluded,PatternTest{clear.version,tag,false,literal,{},n,true});
            }
            locations.emplace(id,std::move(loc));
            return {Kind::PendingSearch,pos,{},{},id};
        }
        auto gap=sub(a.value,n);
        if (same_position(n,{},phase,guard)) return {Kind::Order,number(1)};
        if (nonnegative(sub(number(-1),gap),phase,guard)) return {Kind::Order,{}};
        auto start=suffix?gap:Poly{};
        unsigned source=pattern?pattern->version:0;
        if (inst.op==Op::ContainsText) {
            if (auto result=search(a,pattern,literal,inst.op,n,phase,guard))
                return {Kind::Order,number(result->kind==Kind::Found)};
            tests.emplace(++serial,PatternTest{a.version,source,false,literal,{},n,true});
            return {Kind::Match,std::move(gap),{},{},serial};
        }
        for (auto [id,matched]:bounds.searches) {
            const auto& test=tests.at(id);
            if (!matched && pattern && test.pattern && contiguous_part(test.source,a.version) &&
                contiguous_part(pattern->version,test.pattern)) return {Kind::Order,{}};
        }
        if (literal) {
            if (auto result=literal_edge(a,literal->data.bytes(),suffix,phase,guard))
                return {Kind::Order,number(*result)};
        } else {
            for (auto [id,matched]:bounds.matches) {
                const auto& test=tests.at(id);
                if (test.suffix==suffix && !test.literal && same_byte_view(test.source,a.version) &&
                    same_byte_view(test.pattern,source))
                    return {Kind::Order,number(matched)};
            }
            if (nonnegative(gap,phase,guard)) {
                auto part=view_result({a.version,a.value,start,number(1)},n);
                if (same_sequence(part,*pattern,phase,guard)) return {Kind::Order,number(1)};
            }
        }
        tests.emplace(++serial,PatternTest{a.version,source,suffix,literal,std::move(start),n});
        return {Kind::Match,std::move(gap),{},{},serial};
    }
    Symbol compare_bytes(const Symbol& a,const Value& literal,Op op,Phase phase,const Symbol* guard) {
        need(literal.type.kind==TypeKind::Bytes);
        auto n=constant(Int(width,literal.data.size()));
        // Empty-buffer tests also refine the length on each branch.
        if (n.empty()) return expression(op,a.value,n);
        if (nonnegative(sub(sub(a.value,n),number(1)),phase,guard) ||
            nonnegative(sub(sub(n,a.value),number(1)),phase,guard))
            return {Kind::Order,number(op==Op::NotEqual)};
        need(same_position(a.value,n,phase,guard));
        // With equal lengths a prefix match is exact equality. Its
        // negation also remains local to the branch where it was tested.
        if (auto match=literal_edge(a,literal.data.bytes(),false,phase,guard))
            return {Kind::Order,number(*match==(op==Op::Equal))};
        // Equality of a one-byte slice is precisely equality of its cell.
        // Keep the sign split for != local to this immutable input version.
        if (check_paths && phase==Phase::Entry && literal.data.size()==1) {
            auto cell=read(a.version,{Kind::Integer,{}},Type::natural(8),phase,guard);
            if (can_widen(cell))
                return expression(op,widen(cell).value,number(static_cast<unsigned char>(literal.data.bytes()[0])));
        }
        tests.emplace(++serial,PatternTest{a.version,0,false,&literal,{},n});
        return {op==Op::Equal?Kind::Match:Kind::Mismatch,{},{},{},serial};
    }
    Poly quotient(const Poly& lhs,const Poly& rhs,Phase phase,const Symbol* guard) {
        if (auto q=floor_polynomial(lhs,rhs)) return *q;
        // A loop or slice count is a candidate only. Recheck both
        // inequalities again for this particular division.
        for (const auto& count:bounds.counts) {
            auto remainder=sub(lhs,mul(count,rhs));
            if (nonnegative(remainder,phase,guard) &&
                nonnegative(sub(sub(rhs,number(1)),remainder),phase,guard)) return count;
        }
        if (nonnegative(lhs,phase,guard)) {
            if (nonnegative(sub(sub(rhs,number(1)),lhs),phase,guard)) return {};
            // floor(n/w) = ceil((n-w+1)/w). The numerator is nonnegative
            // and floor_polynomial has checked the positive constant divisor.
            if (check_paths && phase==Phase::Entry)
                return trip_count(sub(lhs,sub(rhs,number(1))),rhs,true);
        }
        throw Unsupported{};
    }
    // Structural equality is exact or unknown. Different handles alone
    // are never evidence of inequality. Charge every visit to a shared DAG.
    bool equal_fields(const Symbol& a,const Symbol& b,Phase phase,const Symbol* guard,unsigned depth=0) {
        need(depth<32 && fuel);
        --fuel;
        if ((a.kind==Kind::Found || a.kind==Kind::Absent) &&
            (b.kind==Kind::Found || b.kind==Kind::Absent) && a.kind!=b.kind) return false;
        // Nonempty literal lists of Bytes still use the structural path.
        if ((a.kind==Kind::Chunks && b.kind==Kind::Parts) ||
            (b.kind==Kind::Chunks && a.kind==Kind::Parts)) {
            const auto& chunks=a.kind==Kind::Chunks?a:b;
            need(same_position(chunks.value,{},phase,guard));
            return nodes.at(a.kind==Kind::Parts?a.version:b.version).fields.empty();
        }
        need(a.kind==b.kind);
        if (a.kind==Kind::Unit || a.kind==Kind::Absent) return true;
        if (a.kind==Kind::Chunks) {
            if (!decide({Kind::Equality,sub(a.value,b.value)},phase,guard)) return false;
            if (same_position(a.value,{},phase,guard)) return true;
            need(a.version && a.version==b.version && a.stride==b.stride &&
                 same_position(a.position,b.position,phase,guard));
            return true;
        }
        if (a.kind==Kind::List || a.kind==Kind::OpaqueItem) {
            if (a.kind==Kind::List) {
                if (!decide({Kind::Equality,sub(a.value,b.value)},phase,guard)) return false;
                if (same_position(a.value,{},phase,guard)) return true;
            }
            need(a.version && a.version==b.version && same_position(a.position,b.position,phase,guard));
            if (a.kind==Kind::List && a.stride!=b.stride)
                need(same_position(a.value,number(1),phase,guard));
            return true;
        }
        if (a.kind==Kind::Integer || a.kind==Kind::Found)
            return decide({Kind::Equality,sub(a.value,b.value)},phase,guard);
        if (a.kind==Kind::Array) {
            need(a.version==b.version || same_sequence(a,b,phase,guard));
            return true;
        }
        need(a.kind==Kind::Aggregate || a.kind==Kind::Variant || a.kind==Kind::Parts);
        const auto& left=nodes.at(a.version);
        const auto& right=nodes.at(b.version);
        if (left.tag!=right.tag || left.fields.size()!=right.fields.size()) return false;
        for (std::size_t i=0;i<left.fields.size();++i)
            if (!equal_fields(left.fields[i],right.fields[i],phase,guard,depth+1)) return false;
        return true;
    }
    Symbol try_integer(const Instruction& inst,const Symbol& a,Phase phase,const Symbol* guard) {
        need(integer_conversion_result(inst.result.type));
        auto [low,high]=limits(inst.result.type.type_arguments[0]);
        auto value=widen(a);
        for (const auto& gap:{sub(value.value,low),sub(high,value.value)}) {
            if (nonnegative(gap,phase,guard)) continue;
            if (nonnegative(sub(number(-1),gap),phase,guard)) return {Kind::Rejected,{}};
            return {Kind::Order,add(gap,number(1))};
        }
        return {Kind::Converted,std::move(value.value)};
    }
    // Split a nonnegative machine integer into high and low bits. A
    // reduced polynomial is only a candidate until it fits the low field.
    std::pair<Poly,Poly> split_bits(const Poly& x,unsigned shift,unsigned bits,
                                   Phase phase,const Symbol* guard) {
        if (!shift) return {x,{}};
        if (shift>=bits) return {{},x};
        auto scale=constant(Int::getOneBitSet(width,shift));
        auto mask=sub(scale,number(1));
        auto fits=[&](const Poly& low) {
            return nonnegative(low,phase,guard) && nonnegative(sub(mask,low),phase,guard);
        };
        // A byte extracted from (x >> i) has (x >> (i+8)) above it.
        // Look up that quotient instead of projecting every unrelated
        // witness in the frame. Recheck both bounds before reuse.
        const Poly* source=&x;
        unsigned amount=shift;
        for (const auto& hint:bounds.shifts) {
            if (hint.high==x) {
                source=&hint.source;
                amount+=hint.amount;
                break;
            }
        }
        for (const auto& hint:bounds.shifts) {
            if (hint.amount!=amount || hint.source!=*source) continue;
            auto rest=sub(x,mul(hint.high,scale));
            if (fits(rest)) return {hint.high,std::move(rest)};
        }
        auto low=reduce_mod(x,scale);
        if (fits(low)) {
            auto high=floor_polynomial(sub(x,low),scale);
            need(high.has_value());
            return {std::move(*high),std::move(low)};
        }
        // Euclidean division has a unique integer witness. Keep any
        // new witness local to entry paths, never across a loop backedge.
        need(phase==Phase::Entry);
        auto high_id=next_fresh();
        auto high=fresh_integer();
        low=sub(x,mul(high,scale));
        try {
            auto [minimum,maximum]=bounds.shifted_range(x,shift,bits);
            bounds.assume(sub(high,constant(minimum)),fuel);
            bounds.assume(sub(constant(maximum),high),fuel);
            bounds.assume(low,fuel);
            bounds.assume(sub(mask,low),fuel);
        } catch (const Excluded&) {throw Unsupported{};}
        // The quotient is uniquely determined by x and the constant shift.
        // Keep its bounds path-local even when it can name a byte offset.
        if (stable_position(x)) stable_index_ids.insert(high_id);
        bounds.shifts.push_back({*source,high,amount});
        bounds.counts.push_back(high);
        return {std::move(high),std::move(low)};
    }
    Symbol packed(Op op,const Type& type,Poly x,Poly y,Phase phase,const Symbol* guard) {
        need(type.is_fixed_integer() && !type.is_signed() && type.bits<=width-2);
        // A path may fix the packed byte before the decoder masks it.
        if (phase==Phase::Entry) x=bounds.resolve(std::move(x));
        auto literal_bits=[](const Poly& p) {
            if (p.empty()) return Int(width,0);
            need(p.size()==1 && p.begin()->first.empty());
            const auto& v=p.begin()->second;
            need(!v.isNegative() && !v[0]);
            return v.lshr(1);
        };
        if (op==Op::BitAnd || op==Op::BitOr || op==Op::BitXor) {
            if (x==y) return {Kind::Integer,op==Op::BitXor?Poly{}:std::move(x)};
            if (x.empty() || y.empty()) {
                if (op==Op::BitAnd) return {Kind::Integer,{}};
                return {Kind::Integer,x.empty()?std::move(y):std::move(x)};
            }
            auto separated=[&](const Poly& high,const Poly& low) {
                unsigned zeros=type.bits+1;
                for (const auto& [key,v]:high) zeros=std::min(zeros,v.countr_zero());
                // Stored coefficients are doubled. A common factor of
                // 2^(k+1) leaves k zero bits in the actual integer.
                return zeros>1 && nonnegative(sub(constant(Int::getLowBitsSet(width,zeros-1)),low),phase,guard);
            };
            if (op!=Op::BitAnd && (separated(x,y) || separated(y,x)))
                return {Kind::Integer,add(std::move(x),y)};
            if (!y.rbegin()->first.empty()) std::swap(x,y);
            const auto mask=literal_bits(y);
            need(mask.getActiveBits()<=type.bits);
            // XOR by the same mask is its own inverse. A symbolic result
            // can depend on quotient witnesses, so keep it on this path.
            if (op==Op::BitXor) {
                for (const auto& prior:bounds.xor_masks) {
                    need(fuel);
                    --fuel;
                    if (mask==prior.mask && x==prior.masked)
                        return {Kind::Integer,prior.source};
                }
            }
            // Masking off a continuation bit can expose a known digit.
            // Keep its expression intact instead of reducing coefficients
            // separately and introducing a second quotient witness.
            if (op==Op::BitAnd && mask==Int::getLowBitsSet(width,type.bits-1)) {
                // Re-reading an immutable input can reuse the same high bit.
                // Validate the remainder against the current path as in split_bits.
                for (const auto& hint:bounds.shifts) {
                    if (hint.amount==type.bits-1 && hint.source==x)
                        return {Kind::Integer,split_bits(x,type.bits-1,type.bits,phase,guard).second};
                }
                auto top=constant(mask);
                auto fits=[&](const Poly& digit) {
                    return nonnegative(digit,phase,guard) && nonnegative(sub(top,digit),phase,guard);
                };
                if (bounds.implies(x) && bounds.implies(sub(top,x))) return {Kind::Integer,std::move(x)};
                auto rest=sub(x,add(top,number(1)));
                if (fits(rest)) return {Kind::Integer,std::move(rest)};
                if (fits(x)) return {Kind::Integer,std::move(x)};
            }
            // Each run [first,last) selects low(last) - low(first).
            // Runs are disjoint, so their sum is exactly the intersection.
            Poly common;
            for (unsigned bit=0;bit<type.bits;) {
                if (!mask[bit]) {++bit;continue;}
                const auto first=bit;
                while (bit<type.bits && mask[bit]) ++bit;
                auto upper=split_bits(x,bit,type.bits,phase,guard).second;
                auto lower=split_bits(x,first,type.bits,phase,guard).second;
                common=add(std::move(common),sub(std::move(upper),lower));
            }
            if (op==Op::BitAnd) return {Kind::Integer,std::move(common)};
            // In mathematical integers x+y counts the common bits twice.
            auto combined=add(sub(x,common),y);
            if (op==Op::BitXor) {
                combined=sub(std::move(combined),common);
                if (phase==Phase::Entry)
                    bounds.xor_masks.push_back({std::move(x),combined,mask});
            }
            return {Kind::Integer,std::move(combined)};
        }
        const unsigned n=literal_bits(y).getLimitedValue(type.bits);
        if (op==Op::Shr) return {Kind::Integer,split_bits(x,n,type.bits,phase,guard).first};
        need(op==Op::Shl);
        // Only accept a lossless left shift, independent of overflow policy.
        return arithmetic(type,mul(x,constant(Int::getOneBitSet(width,n))),phase,guard);
    }
    void execute(std::span<const Instruction> instructions,State& state,Phase phase,
                 const Symbol* guard=nullptr,unsigned depth=1,const Function* owner=nullptr) {
        if (!owner) {
            depth=frame.depth;
            owner=frame.function;
        }
        for (const auto& inst:instructions) {
            need(fuel);
            --fuel;
            auto op=inst.op;
            // Only compare unknown elements by exact input position.
            if (op!=Op::ListAppend && op!=Op::ListAppendCow && op!=Op::WriteBE && op!=Op::WriteLE &&
                op!=Op::Product && op!=Op::Tuple)
                for (auto id:inst.operands) if (get(state,id).kind==Kind::OpaqueItem)
                    need((op==Op::Equal || op==Op::NotEqual) && !inst.literal);
            auto put=[&](Symbol s){need(state.emplace(inst.result.id,std::move(s)).second);};
            if ((op==Op::Constant && inst.result.type.is_blob()) ||
                ((op==Op::Constant || op==Op::Array || op==Op::ArrayFill) && inst.result.type.is_array())) {
                put(initialized_array(inst,state));
                continue;
            }
            if (op==Op::Constant && proof_list(inst.result.type)) {
                put({Kind::List,constant(Int(width,inst.literal->items().size()))});
                continue;
            }
            if (op==Op::Constant) {
                if (inst.result.type.kind==TypeKind::Unit) put({Kind::Unit,{}});
                else if (inst.result.type.kind==TypeKind::Bool)
                    put({Kind::Order,number(!inst.literal->bits.isZero())});
                else put({Kind::Integer,literal(*inst.literal)});
                continue;
            }
            if (op==Op::ClosureCreate || op==Op::FunctionRef) {
                const auto& target=module.function(inst.callee);
                need(phase==Phase::Entry && target.visible_parameter_count()==1 &&
                     target.result.kind==TypeKind::Bool && inst.operands.size()==target.capture_count);
                State captures;
                for (std::size_t i=0;i<inst.operands.size();++i)
                    captures.emplace(target.parameters[i+1].id,get(state,inst.operands[i]));
                Symbol callback{Kind::Predicate,{}};
                callback.version=++serial;
                predicates.emplace(callback.version,Predicate{&target,std::move(captures)});
                put(std::move(callback));
                continue;
            }
            // Summarize contiguous views first. Exact execution can instead
            // keep independent, variable-width pieces for a bounded join.
            if (!expand_calls && op==Op::List && inst.operands.empty() &&
                inst.result.type.sequence_element().kind==TypeKind::Bytes) {
                if (check_paths && phase==Phase::Entry) retry_exact=true;
                put({Kind::Chunks,{}});
                continue;
            }
            if (op==Op::List && proof_list(inst.result.type)) {
                auto size=constant(Int(width,inst.operands.size()));
                if (inst.index) {
                    // Packed runs contribute their expanded length.
                    for (auto id:inst.operands) {
                        const auto& item=get(state,id);
                        if (item.kind==Kind::List) size=add(size,sub(item.value,number(1)));
                    }
                    need(size==constant(Int(width,*inst.index)));
                }
                put({Kind::List,std::move(size)});
                continue;
            }
            if (op==Op::Product || op==Op::Tuple || op==Op::List ||
                (op==Op::MakeVariant && !integer_option(inst.result.type))) {
                need(phase!=Phase::Header);
                put(construct(inst,state));
                continue;
            }
            if (op==Op::MakeVariant) {
                need(integer_option(inst.result.type) && inst.index);
                if (*inst.index) put({Kind::Found,integer(widen(get(state,inst.operands.at(0))))});
                else put({Kind::Absent,{}});
                continue;
            }
            if (op==Op::Call) {put(call(inst,state,phase,guard,depth));continue;}
            need(!inst.operands.empty());
            const auto& a=get(state,inst.operands[0]);
            // Text has a byte representation here, not scalar coordinates.
            if (op==Op::FindBytes || op==Op::RFindBytes || op==Op::ContainsText ||
                op==Op::StartsWith || op==Op::EndsWith || op==Op::Index || op==Op::GetIndex ||
                op==Op::CheckIndex) need(!operand_type(*owner,inst.operands[0]).is_text());
            if (op==Op::EncodeUtf8) {
                need(a.kind==Kind::Array);
                put(a);
            } else if (op==Op::DecodeUtf8) {
                auto decoded=decode_utf8(a,phase,guard);
                need(decoded.has_value());
                put(*decoded);
            } else if (op==Op::ListLength) {
                need(a.kind==Kind::List || a.kind==Kind::Chunks || a.kind==Kind::Parts);
                put({Kind::Integer,a.value});
            } else if ((op==Op::ListAppend || op==Op::ListAppendCow) && a.kind==Kind::Parts) {
                // Both append forms preserve any earlier snapshot. Charge the
                // copy before materializing the new immutable list.
                const auto& previous=nodes.at(a.version);
                need(phase==Phase::Entry && previous.fields.size()<maximum_list_elements &&
                     fuel>previous.fields.size());
                fuel-=previous.fields.size()+1;
                Node next=previous;
                next.fields.push_back(get(state,inst.operands.at(1)));
                auto size=constant(Int(width,next.fields.size()));
                nodes.emplace(++serial,std::move(next));
                put({Kind::Parts,std::move(size),{},{},serial});
            } else if ((op==Op::ListAppend || op==Op::ListAppendCow) && a.kind==Kind::Chunks) {
                // A homogeneous list of adjacent forward views reconstructs
                // one input range on join. Check every chunk before extending.
                const auto& chunk=get(state,inst.operands.at(1));
                need(chunk.kind==Kind::Array && chunk.value.size()==1 &&
                     chunk.value.begin()->first.empty() && chunk.value.begin()->second.isStrictlyPositive());
                auto view=origin(chunk,phase,guard);
                need(byte_inputs.contains(view.source) && view.step==number(1));
                auto size=add(a.value,number(1));
                need(nonnegative(sub(constant(Int(width,maximum_list_elements)),size),phase,guard));
                if (a.value.empty())
                    put({Kind::Chunks,std::move(size),{},chunk.value,view.source,std::move(view.first)});
                else {
                    need(a.version==view.source && a.stride==chunk.value &&
                         same_position(list_position(a,a.value),view.first,phase,guard));
                    put({Kind::Chunks,std::move(size),{},a.stride,a.version,a.position});
                }
            } else if (op==Op::ListAppend || op==Op::ListAppendCow ||
                       (op==Op::Add && proof_list(inst.result.type))) {
                need(a.kind==Kind::List);
                auto b=appended_item(get(state,inst.operands.at(1)));
                need(op!=Op::Add || b.kind==Kind::List);
                auto size=add(a.value,op==Op::Add?b.value:number(1));
                need(nonnegative(sub(constant(Int(width,maximum_list_elements)),size),phase,guard));
                Symbol out{Kind::List,std::move(size)};
                // Extend a slice only with its exact next cell. The first
                // element determines the source and offset of an empty list.
                if (b.version && (op==Op::Add || b.kind==Kind::OpaqueItem)) {
                    if (a.value.empty()) {
                        out.version=b.version;
                        out.position=b.position;
                        out.stride=b.stride;
                    } else if (a.version==b.version && (op!=Op::Add || a.stride==b.stride) &&
                               same_position(list_position(a,a.value),b.position,phase,guard)) {
                        out.version=a.version;
                        out.position=a.position;
                        out.stride=a.stride;
                    }
                }
                if (op==Op::Add && b.value.empty()) out=a;
                put(std::move(out));
            } else if (op==Op::StartsWith || op==Op::EndsWith || op==Op::ContainsText ||
                op==Op::FindBytes || op==Op::RFindBytes) {
                put(match_pattern(inst,state,a,phase,guard));
            } else if (op==Op::Slice) {
                auto plan=selection(inst,state,phase,guard);
                bool forward=nonnegative(plan.distance,phase,guard);
                need(forward || nonnegative(sub({},plan.distance),phase,guard));
                put(slice(std::move(plan),forward,phase==Phase::Entry));
            } else if (op==Op::IsVariant && a.kind==Kind::Variant) {
                put({Kind::Order,number(inst.index==nodes.at(a.version).tag)});
            } else if ((op==Op::VariantProject && a.kind==Kind::Variant) ||
                       (op==Op::Project && a.kind==Kind::Aggregate)) {
                const auto& node=nodes.at(a.version);
                need(op==Op::Project || inst.variant==node.tag);
                need(inst.index && *inst.index<node.fields.size());
                put(node.fields[*inst.index]);
            } else if (op==Op::JoinList || op==Op::TextJoin) {
                need(inst.result.type.kind==TypeKind::Bytes);
                if (op==Op::TextJoin) {
                    auto result=a;
                    for (auto id:std::span(inst.operands).subspan(1))
                        result=concatenate(result,get(state,id),phase,guard);
                    put(std::move(result));
                } else {
                    const auto& list=get(state,inst.operands[1]);
                    if (list.kind==Kind::Chunks) {
                        if (list.value.empty()) put({Kind::Array,{},{},{},++serial});
                        else {
                            need(a.kind==Kind::Array && a.value.empty() && list.version && !list.stride.empty());
                            auto size=mul(list.value,list.stride);
                            const auto& extent=byte_inputs.at(list.version);
                            if (serialized.contains(list.version) || row_bytes.contains(list.version))
                                need(nonnegative(sub(constant(Int::getSignedMaxValue(64)-1),size),phase,guard));
                            need(nonnegative(list.position,phase,guard) && nonnegative(size,phase,guard) &&
                                 nonnegative(sub(sub(extent,list.position),size),phase,guard));
                            put(view_result({list.version,extent,list.position,number(1)},std::move(size)));
                        }
                        continue;
                    }
                    need(list.kind==Kind::Parts);
                    const auto& parts=nodes.at(list.version).fields;
                    need(fuel>=parts.size());
                    fuel-=parts.size();
                    if (a.kind==Kind::Array && a.value.empty()) {
                        if (auto row=interleave(parts,phase,guard)) {
                            put(std::move(*row));
                            continue;
                        }
                    }
                    if (parts.empty()) put({Kind::Array,{},{},{},++serial});
                    else {
                        auto result=parts.front();
                        for (std::size_t i=1;i<parts.size();++i)
                            result=concatenate(concatenate(result,a,phase,guard),parts[i],phase,guard);
                        put(std::move(result));
                    }
                }
            } else if (op==Op::WriteBE || op==Op::WriteLE) {
                const auto& type=operand_type(*owner,inst.operands[0]);
                put(write_integer(type,a,big_endian(inst)));
            } else if (op==Op::ReadBE || op==Op::ReadLE) {
                auto value=read_integer(inst,state,a,phase,guard);
                need(value.kind==Kind::Found || value.kind==Kind::OpaqueSome || value.kind==Kind::Absent);
                put(std::move(value));
            } else if (op==Op::TryConvert) {
                auto value=try_integer(inst,a,phase,guard);
                need(value.kind==Kind::Converted || value.kind==Kind::Rejected);
                put(std::move(value));
            } else if (op==Op::IsVariant && (a.kind==Kind::Converted || a.kind==Kind::Rejected)) {
                need(inst.index && *inst.index<=1);
                put({Kind::Order,number(*inst.index==(a.kind==Kind::Rejected))});
            } else if (op==Op::VariantProject && a.kind==Kind::Rejected) {
                // try_integer only models fixed integers. Its rejection is a
                // proved range violation, never a distinct-type constraint.
                need(inst.variant==1 && inst.index==0 && inst.result.type==Type::conversion_error());
                nodes.emplace(++serial,Node{0,{}}); // ConversionError.OutOfRange
                put({Kind::Variant,{},{},{},serial});
            } else if (op==Op::VariantProject && a.kind==Kind::Converted) {
                need(inst.variant==0 && inst.index==0);
                put({Kind::Integer,a.value});
            } else if (op==Op::ConvertExact) {
                need(inst.result.type.is_fixed_integer());
                put(widen(a));
            } else if (op==Op::ArrayToBytes || op==Op::BytesToArray) {
                // Verified MIR restricts this conversion to Array[UInt[8], N].
                // Subsequent stores allocate new versions, so the snapshot
                // keeps both its exact length and the original byte order.
                need(a.kind==Kind::Array);
                if (op==Op::BytesToArray)
                    need(same_position(a.value,constant(Int(width,inst.result.type.extent)),phase,guard));
                if (op==Op::ArrayToBytes && inst.operands.size()==2) {
                    auto count=integer(get(state,inst.operands[1]));
                    need(nonnegative(count,phase,guard) && nonnegative(sub(a.value,count),phase,guard));
                    put(slice({{a.version,a.value,number(0),number(1)},count,number(1)},true,phase==Phase::Entry));
                } else put(a);
            } else if (op==Op::Add && inst.result.type.kind==TypeKind::Bytes) {
                put(concatenate(a,get(state,inst.operands[1]),phase,guard));
            } else if (op==Op::ArrayLength || op==Op::ByteLength) {
                need(a.kind==Kind::Array);
                put({Kind::Integer,a.value});
            } else if (op==Op::GetIndex) {
                need(a.kind==Kind::Array && integer_option(inst.result.type));
                auto index=inst.literal?Symbol{Kind::Integer,literal(*inst.literal)}:get(state,inst.operands[1]);
                auto pos=integer(index);
                auto room=sub(sub(a.value,pos),number(1));
                if (!bounds.implies(room) && nonnegative(sub(pos,a.value),phase,guard)) put({Kind::Absent,{}});
                else {
                    need(nonnegative(pos,phase,guard) && nonnegative(room,phase,guard));
                    auto cell=read(a.version,index,inst.result.type.type_arguments[0],phase,guard);
                    put({Kind::Found,integer(widen(cell))});
                }
            } else if (op==Op::Index || op==Op::CheckIndex || op==Op::ReplaceIndex) {
                need((a.kind==Kind::Array || a.kind==Kind::List || a.kind==Kind::Parts) &&
                     (inst.literal || inst.operands.size()>=2));
                const auto index=inst.literal?Symbol{Kind::Integer,literal(*inst.literal)}:get(state,inst.operands[1]);
                const bool interval=index.kind==Kind::Interval || index.kind==Kind::Remainder;
                const auto& low=interval?index.value:integer(index);
                const auto& high=interval?index.stop:low;
                need(nonnegative(low,phase,guard));
                need(nonnegative(sub(sub(a.value,high),number(1)),phase,guard));
                if (op==Op::CheckIndex) put(index);
                else if (a.kind==Kind::Parts) {
                    need(op==Op::Index && !interval);
                    auto offset=bounds.resolve(low);
                    need(nonnegative_constant(offset) && (offset.empty() || !offset.begin()->second[0]));
                    auto i=offset.empty()?0:offset.begin()->second.lshr(1).getLimitedValue();
                    const auto& fields=nodes.at(a.version).fields;
                    need(i<fields.size());
                    put(fields[i]);
                } else if (a.kind==Kind::List) {
                    need(op==Op::Index);
                    if (a.version && !interval)
                        put(indexed_item(a,low));
                    else put({Kind::OpaqueItem,{}});
                } else if (op==Op::ReplaceIndex) {
                    const auto& element=get(state,inst.operands[2]);
                    if (index.kind==Kind::Integer && !element.residue && element.version==a.version &&
                        element.position==index.value) {
                        put(a);
                        continue;
                    }
                    if (restores(a.version,index,element,[&](const Poly& p){return nonnegative(p,phase,guard);})) {
                        put(a);
                        continue;
                    }
                    // A point update after a loop can repeat a value
                    // already established by its summary. Compare exact
                    // values or identical source cells, never intervals.
                    if (auto it=writes.find(a.version);it!=writes.end() && it->second.length &&
                        index.kind==Kind::Integer) {
                        auto prior=read(a.version,index,inst.result.type.sequence_element(),phase,guard);
                        if ((prior.kind==Kind::Integer && element.kind==Kind::Integer &&
                             same_position(prior.value,element.value,phase,guard)) ||
                            (prior.version && prior.version==element.version && prior.kind==element.kind &&
                             prior.residue==element.residue && same_position(prior.position,element.position,phase,guard))) {
                            put(a);
                            continue;
                        }
                    }
                    Symbol updated=a;
                    updated.version=++serial;
                    writes.emplace(updated.version,Write{a.version,index,element});
                    put(std::move(updated));
                } else put(read(a.version,index,inst.result.type,phase,guard));
            } else if (op==Op::IsVariant && a.kind==Kind::PendingSearch) {
                need(inst.index && *inst.index<=1);
                const auto& location=locations.at(a.version);
                put({*inst.index?Kind::Match:Kind::Mismatch,sub(location.upper,location.lower),{},{},a.version});
            } else if (op==Op::VariantProject && a.kind==Kind::PendingSearch) {
                auto outcome=bounds.outcomes.find(a.version);
                need(inst.variant==1 && inst.index==0 && outcome!=bounds.outcomes.end() && outcome->second);
                put({Kind::Integer,a.value});
            } else if (op==Op::IsVariant && (a.kind==Kind::Found || a.kind==Kind::OpaqueSome || a.kind==Kind::Absent)) {
                need(inst.index && *inst.index<=1);
                put({Kind::Order,number(*inst.index==(a.kind!=Kind::Absent))});
            } else if (op==Op::VariantProject && a.kind==Kind::OpaqueSome) {
                need(inst.variant==1 && inst.index==0);
                auto word=a;
                word.kind=Kind::OpaqueItem;
                put(std::move(word));
            } else if (op==Op::VariantProject && a.kind==Kind::Found) {
                need(inst.variant==1 && inst.index==0);
                put({Kind::Integer,a.value});
            } else if (op==Op::IsVariant) {
                need(phase==Phase::Header && a.kind==Kind::Next && inst.index==1);
                put({Kind::Present,a.value,a.stop,a.stride});
            } else if (op==Op::VariantProject) {
                need(phase==Phase::Body && guard && guard->kind==Kind::Present &&
                     inst.variant==1 && inst.index==0 && a.kind==Kind::Next &&
                     a.value==guard->value && a.stop==guard->stop && a.stride==guard->stride);
                put({Kind::Pair,a.value,a.stop,a.stride});
            } else if (op==Op::Project) {
                need(a.kind==Kind::Pair && phase==Phase::Body);
                if (inst.index==0) put({Kind::Integer,a.value});
                else {
                    need(inst.index==1);
                    put({Kind::Cursor,add(a.value,a.stride),a.stop,a.stride});
                }
            } else if (op==Op::Require || op==Op::Ensure || op==Op::Assert) {
                need(op!=Op::Require || depth>1); // root requires split the entry path
                try {
                    need(decide(a,phase,guard));
                } catch (const Unsupported&) {
                    suggest_replay(a,phase,guard);
                    throw;
                }
                if (op==Op::Ensure && depth==1) {
                    need(phase==Phase::Exit || (check_paths && phase==Phase::Entry));
                    ensured=true;
                }
            } else if (op==Op::BitNot) {
                need(inst.result.type.is_fixed_integer() && !inst.result.type.is_signed());
                put({Kind::Integer,sub(limits(inst.result.type).second,integer(widen(a)))});
            } else if (op==Op::Not) {
                if (a.kind==Kind::Order) put({Kind::Order,sub(number(1),a.value)});
                else if (a.kind==Kind::Match || a.kind==Kind::Mismatch) {
                    auto opposite=a;
                    opposite.kind=a.kind==Kind::Match?Kind::Mismatch:Kind::Match;
                    put(std::move(opposite));
                }
                else {
                    need(a.kind==Kind::Equality || a.kind==Kind::NotEqual);
                    put({a.kind==Kind::Equality?Kind::NotEqual:Kind::Equality,a.value});
                }
            } else if (op==Op::Neg) {
                put(arithmetic(inst.result.type,sub({},integer(a)),phase,guard));
            } else {
                need(inst.literal || inst.operands.size()==2);
                if ((op==Op::Equal || op==Op::NotEqual) && !inst.literal &&
                    (a.kind==Kind::OpaqueItem || get(state,inst.operands[1]).kind==Kind::OpaqueItem)) {
                    auto left=list_item(a),right=list_item(get(state,inst.operands[1]));
                    bool equal=equal_fields(left,right,phase,guard);
                    put({Kind::Order,number(equal==(op==Op::Equal))});
                    continue;
                }
                if ((op==Op::Equal || op==Op::NotEqual) && !inst.literal &&
                    (a.kind==Kind::List || a.kind==Kind::Chunks ||
                     a.kind==Kind::Aggregate || a.kind==Kind::Variant || a.kind==Kind::Parts ||
                     a.kind==Kind::Found || a.kind==Kind::Absent)) {
                    bool equal=equal_fields(a,get(state,inst.operands[1]),phase,guard);
                    put({Kind::Order,number(equal==(op==Op::Equal))});
                    continue;
                }
                if ((op==Op::Equal || op==Op::NotEqual || is_ordering(op)) && check_paths && phase==Phase::Entry &&
                    (a.kind==Kind::Interval || (!inst.literal && get(state,inst.operands[1]).kind==Kind::Interval))) {
                    auto b=inst.literal?Symbol{Kind::Integer,literal(*inst.literal)}:get(state,inst.operands[1]);
                    // For two cells preserve the existing position proof below.
                    // Distinct polynomials can denote the same index on this path.
                    if ((is_ordering(op) || a.kind==Kind::Integer || b.kind==Kind::Integer) &&
                        can_widen(a) && can_widen(b)) {
                        auto left=widen(a),right=widen(b);
                        put(expression(op,left.value,right.value));
                        continue;
                    }
                }
                if ((op==Op::Equal || op==Op::NotEqual) &&
                    (a.kind==Kind::Array || a.kind==Kind::Element || a.kind==Kind::Interval)) {
                    if (inst.literal) {
                        need(a.kind==Kind::Array);
                        put(compare_bytes(a,*inst.literal,op,phase,guard));
                        continue;
                    }
                    const auto& b=get(state,inst.operands[1]);
                    need(a.kind==b.kind && a.version && b.version);
                    if (a.kind==Kind::Array && a.version!=b.version) {
                        if (auto literal=byte_literals.find(b.version);literal!=byte_literals.end()) {
                            put(compare_bytes(a,*literal->second,op,phase,guard));
                            continue;
                        }
                        if (auto literal=byte_literals.find(a.version);literal!=byte_literals.end()) {
                            put(compare_bytes(b,*literal->second,op,phase,guard));
                            continue;
                        }
                        need(same_sequence(a,b,phase,guard));
                    } else need(a.version==b.version && a.residue==b.residue &&
                                same_position(a.position,b.position,phase,guard));
                    put({Kind::Order,number(op==Op::Equal)});
                    continue;
                }
                if ((op==Op::Equal || op==Op::NotEqual) && !inst.literal &&
                    operand_type(*owner,inst.operands[0]).kind==TypeKind::Bool) {
                    const auto& b=get(state,inst.operands[1]);
                    if (a.kind!=Kind::Order || b.kind!=Kind::Order) {
                        // A checked conversion splits the path on an exact length.
                        // Both predicates must be determined on this path.
                        bool equal=decide(a,phase,guard)==decide(b,phase,guard);
                        put({Kind::Order,number(equal==(op==Op::Equal))});
                        continue;
                    }
                    // An order predicate holds exactly when its gap is positive.
                    // Exclude both disagreeing quadrants before identifying it
                    // with another predicate. Unknown is never a false result.
                    auto yes_a=sub(a.value,number(1)),no_a=sub({},a.value);
                    auto yes_b=sub(b.value,number(1)),no_b=sub({},b.value);
                    auto impossible=[&](const Poly& x,const Poly& y) {
                        return LinearSystem(*this).inconsistent(bounds.constraints,{x,y});
                    };
                    bool equivalent=impossible(yes_a,no_b) && impossible(no_a,yes_b);
                    need(equivalent || (impossible(yes_a,yes_b) && impossible(no_a,no_b)));
                    put({Kind::Order,number(equivalent==(op==Op::Equal))});
                    continue;
                }
                if (is_ordering(op) && (a.kind==Kind::Interval ||
                    (!inst.literal && get(state,inst.operands[1]).kind==Kind::Interval))) {
                    auto b=inst.literal?Symbol{Kind::Integer,literal(*inst.literal)}:get(state,inst.operands[1]);
                    need((a.kind==Kind::Interval || a.kind==Kind::Integer) &&
                         (b.kind==Kind::Interval || b.kind==Kind::Integer));
                    const auto& left_hi=a.kind==Kind::Interval?a.stop:a.value;
                    const auto& right_hi=b.kind==Kind::Interval?b.stop:b.value;
                    bool first=decide(expression(op,a.value,right_hi),phase,guard);
                    need(first==decide(expression(op,left_hi,b.value),phase,guard));
                    put({Kind::Order,number(first)});
                    continue;
                }
                if (op==Op::Add && (a.kind==Kind::Remainder ||
                    (!inst.literal && get(state,inst.operands[1]).kind==Kind::Remainder))) {
                    bool left=a.kind==Kind::Remainder;
                    auto value=left?a:get(state,inst.operands[1]);
                    auto base=!left?integer(a):inst.literal?literal(*inst.literal):integer(get(state,inst.operands[1]));
                    value.value=arithmetic(inst.result.type,add(base,value.value),phase,guard).value;
                    value.stop=arithmetic(inst.result.type,add(base,value.stop),phase,guard).value;
                    put(std::move(value));
                    continue;
                }
                if (op==Op::Shl || op==Op::Shr || op==Op::BitAnd || op==Op::BitOr || op==Op::BitXor) {
                    auto right=inst.literal?Symbol{Kind::Integer,literal(*inst.literal)}:widen(get(state,inst.operands[1]));
                    auto value=packed(op,inst.result.type,integer(widen(a)),integer(right),phase,guard);
                    // Recover a packed count fixed by an earlier equality.
                    // The high bits can still vary independently.
                    if (phase==Phase::Entry && op==Op::BitAnd) {
                        for (const auto& equation:bounds.equalities) {
                            need(fuel);
                            --fuel;
                            auto offset=sub(value.value,equation);
                            if (nonnegative_constant(offset)) {value.value=std::move(offset);break;}
                            offset=add(value.value,equation);
                            if (nonnegative_constant(offset)) {value.value=std::move(offset);break;}
                        }
                    }
                    put(std::move(value));
                    continue;
                }
                const auto& lhs=integer(a);
                auto rhs=inst.literal?literal(*inst.literal):integer(get(state,inst.operands[1]));
                if (op==Op::FloorDiv) {
                    put({Kind::Integer,quotient(lhs,rhs,phase,guard)});
                } else if (check_paths && op==Op::Mod) {
                    need(nonnegative(sub(rhs,number(1)),phase,guard));
                    put(remainder(lhs,rhs));
                } else {
                    auto value=expression(op,lhs,rhs);
                    if (value.kind==Kind::Integer)
                        value=arithmetic(inst.result.type,std::move(value.value),phase,guard);
                    put(std::move(value));
                }
            }
        }
    }
    Poly distance(const Symbol& test) {
        if (test.kind==Kind::Order) return test.value;
        need(test.kind==Kind::Present);
        return test.stride.begin()->second.isNegative()?sub(test.value,test.stop):sub(test.stop,test.value);
    }

    // Can a read in iteration k hit any lane written by iteration j < k?
    // The verified step writes [base + stride*j, base + stride*j + n).
    // Only an infeasible collision lets us use the loop-entry value.
    bool untouched(const Poly& position,const Poly& base,int stride,int n,const Poly& count) {
        auto k=variable(iteration);
        auto j=variable(fn.parameters.size()+1);
        auto offset=sub(position,add(base,mul(number(stride),j)));
        return LinearSystem(*this).inconsistent(bounds.constraints,{
            j,sub(sub(k,j),number(1)),sub(sub(count,k),number(1)),
            offset,sub(number(n-1),offset)
        });
    }
    // Extract the exact signed coefficient of the iteration variable.
    std::optional<int> stride(Poly& p) const {
        const unsigned id=iteration;
        int step=0;
        if (auto it=p.find({id});it!=p.end()) {
            const auto& v=it->second;
            if (v[0] || !v.isSignedIntN(32)) return {};
            step=static_cast<int>(v.getSExtValue()/2);
            p.erase(it);
        }
        for (const auto& [term,_]:p)
            if (std::find(term.begin(),term.end(),id)!=term.end()) return {};
        return step;
    }
    // Collapse one symbolic step only after checking every instruction,
    // including overwritten stores. Walking backwards keeps the final
    // value at each exact position. No other aliases may be discarded.
    std::optional<Write> copy_run(unsigned original,unsigned before,unsigned after,const Poly& count,
                                  const std::map<unsigned,unsigned>& stable) {
        std::map<int,const Write*> lanes;
        Poly reference;
        while (after!=before) {
            need(fuel);
            --fuel;
            auto it=writes.find(after);
            if (it==writes.end()) return {};
            const auto& w=it->second;
            if (w.length || w.index.kind!=Kind::Integer) return {};
            if (lanes.empty()) reference=w.index.value;
            auto offset=sub(w.index.value,reference);
            int lane=0;
            if (!offset.empty()) {
                if (offset.size()!=1 || !offset.begin()->first.empty()) return {};
                const auto& delta=offset.begin()->second;
                if (delta[0] || !delta.isSignedIntN(32)) return {};
                lane=static_cast<int>(delta.getSExtValue()/2);
            }
            lanes.try_emplace(lane,&w);
            after=w.previous;
        }
        if (lanes.empty()) return {};
        // Offsets are relative to one of the writes. A contiguous set
        // of m distinct lanes must move by exactly +/- m per iteration.
        const int n=static_cast<int>(lanes.size());
        const int first=lanes.begin()->first;
        if (lanes.rbegin()->first!=first+n-1) return {};
        Write w=*lanes.begin()->second;
        w.iteration=iteration;
        auto dst=stride(w.index.value);
        if (!dst || (*dst!=n && *dst!=-n && !(*dst==0 && n==1))) return {};
        const auto first_base=w.index.value;
        w.length=mul(count,number(n));
        auto last=sub(count,number(1));
        if (*dst<0) w.index.value=sub(w.index.value,mul(last,number(n)));
        if (!*dst) {
            if (!nonnegative(last,Phase::Exit,nullptr)) return {};
            w.length=number(1);
        }
        // read() has already resolved stores earlier in this step. A read
        // of the header version still needs a check across iterations.
        for (const auto& [lane,store]:lanes) {
            auto value=store->element;
            if (value.kind==Kind::Integer) {
                // Lane offsets count from the lowest address. A repeated
                // write to a fixed address retains only the last value.
                if (*dst<0) value.value=at_iteration(value.value,sub(last,variable(iteration)));
                if (!*dst) value.value=at_iteration(value.value,last);
                w.pattern.emplace_back(std::move(value),0);
                continue;
            }
            if (value.kind!=Kind::Element && value.kind!=Kind::Interval) return {};
            if (value.residue) {
                // A direct read pattern[(k + phase) % d] has the same
                // closed form if the shift relative to the destination
                // is independent of k modulo d.
                auto source=stable.find(value.version);
                if (n!=1 || !*dst || source==stable.end() || stride(value.position)!=0) return {};
                w.period=value.residue->period;
                if (stride(w.period)!=0 || !nonnegative(sub(w.period,number(1)),Phase::Exit,nullptr)) return {};
                w.phase=reduce_mod(sub(value.residue->dividend,store->index.value),w.period);
                if (stride(w.phase)!=0) return {};
                w.element.version=source->second;
                w.element.residue.reset();
                return w;
            }
            if (value.version==before) {
                if (!untouched(value.position,first_base,*dst,n,count)) {
                    // One store per iteration, reading exactly d positions
                    // behind it in traversal order. The first d positions
                    // supply the seed for the entire recurrence.
                    if (n!=1 || !*dst) return {};
                    const auto& target=store->index.value;
                    w.period=*dst>0?sub(target,value.position):sub(value.position,target);
                    if (stride(w.period)!=0 || !nonnegative(sub(w.period,number(1)),Phase::Exit,nullptr)) return {};
                    w.element.version=original;
                    w.element.position=*dst>0?sub(first_base,w.period):add(first_base,number(1));
                    w.phase=sub({},w.element.position);
                    return w;
                }
                if (!stable.contains(original)) return {};
                value.version=original;
            } else {
                auto source=stable.find(value.version);
                if (source==stable.end()) return {};
                value.version=source->second;
            }
            auto src=stride(value.position);
            if (!src) return {};
            if (*dst<=0) value.position=add(value.position,mul(last,number(*src)));
            w.pattern.emplace_back(std::move(value),*dst>0?*src:-*src);
        }
        if (std::any_of(w.pattern.begin(),w.pattern.end(),[](const auto& lane) {
            return lane.first.kind==Kind::Integer;
        })) return w;
        // Collapse a uniform copy to one interval. Then an arbitrary
        // position can be read even when its residue is unknown.
        const auto& [initial,step]=w.pattern.front();
        if (step==n || step==-n || step==0 || !*dst) {
            const int direction=*dst?step/n:0;
            for (int i=0;i<n;++i) {
                const auto& [element,delta]=w.pattern[i];
                if (element.version!=initial.version || delta!=step ||
                    element.position!=add(initial.position,number(direction*i))) return w;
            }
            w.direction=direction;
            w.element=initial;
            w.pattern.clear();
        }
        return w;
    }
    // Induction on the immutable constructor contents. Check the entire
    // chain back to this header, never just a sampled iteration or the
    // last store. Callers must establish preservation on every backedge.
    bool preserves_initial(unsigned original,unsigned before,unsigned after,const Poly& count,
                           const Conditions& conditions={}) {
        if (after==before) return true;
        if (!initial.contains(original)) return false;
        auto k=variable(iteration);
        std::vector<Poly> facts{k,sub(sub(count,k),number(1))};
        if (conditions) facts.insert(facts.end(),conditions->begin(),conditions->end());
        auto holds=[&](const Poly& p) {
            return bounds.implies(p) || LinearSystem(*this).implies(bounds.constraints,facts,p);
        };
        while (after!=before) {
            need(fuel);
            --fuel;
            auto it=writes.find(after);
            if (it==writes.end()) return false;
            const auto& w=it->second;
            if (w.length || !restores(original,w.index,w.element,holds)) return false;
            after=w.previous;
        }
        return true;
    }
    void summarize_copy(const State& start,const State& before,const State& next,
                        const Poly& count,State& done) {
        // The frontend also threads unmodified parameters through the
        // header. Recover their entry identities only for exact self-edges.
        std::map<unsigned,unsigned> stable;
        for (const auto& [id,s]:before) {
            if (s.kind!=Kind::Array || s.version!=get(next,id).version) continue;
            auto original=get(start,id).version;
            if (pending || std::any_of(inputs.begin(),inputs.end(),[&](const auto& entry) {
                return entry.second.kind==Kind::Array && entry.second.version==original;
            })) stable.emplace(s.version,original);
            done.at(id).version=original;
        }
        for (auto& [id,s]:done) {
            if (s.kind!=Kind::Array || frame.arguments->contains(id)) continue;
            auto original=get(start,id).version;
            if (preserves_initial(original,get(before,id).version,get(next,id).version,count)) {
                s.version=original;
                continue;
            }
            auto run=copy_run(original,get(before,id).version,get(next,id).version,count,stable);
            if (!run) continue;
            auto& w=*run;
            w.previous=get(start,id).version;
            // A direct pattern read and propagation through the previous
            // iteration agree on the adjacent seed only when the mapping
            // there is the identity on the same initial array.
            if (!w.direction && w.pattern.empty() && w.previous==w.element.version) {
                auto period=w.period.empty()?number(1):w.period;
                const auto& seed=w.element.position;
                if (reduce_mod(add(seed,w.phase),period).empty()) {
                    if (add(seed,period)==w.index.value) w.direction=1;
                    else if (add(w.index.value,*w.length)==seed) w.direction=-1;
                    if (w.direction) w.period=period;
                }
            }
            if (!w.period.empty() || !w.pattern.empty()) {
                writes.emplace(s.version,std::move(w));
                continue;
            }
            auto input=std::find_if(inputs.begin(),inputs.end(),[&](const auto& entry) {
                return entry.second.kind==Kind::Array && entry.second.version==w.element.version;
            });
            if (input==inputs.end()) {
                // A nested copy may read an enclosing header version.
                // Its stability across rows is checked at composition.
                if (pending) writes.emplace(s.version,std::move(w));
                continue;
            }
            auto& base=w.index.value;
            auto& origin=w.element.position;
            if (w.previous==w.element.version && origin==base &&
                (w.direction==1 || *w.length==number(1))) {
                s.version=w.previous;
                continue;
            }
            // A forward copy covering both arrays is extensionally
            // identical to its source, including for whole-array ensures.
            if (w.direction==1 && origin.empty() && base.empty() && *w.length==s.value &&
                input->second.value==s.value) {
                s.version=w.element.version;
                continue;
            }
            writes.emplace(s.version,std::move(w));
        }
    }
    struct LoopArray {
        Reg id;
        unsigned original;
        bool stable;
    };
    // read() resolves earlier stores in the current iteration. For a
    // read of the loop-header version at k, rule out every write to
    // that cell on a feasible path through an earlier iteration j.
    bool untouched_on_paths(const Symbol& value,Reg source,const Backedge& reader,
                            const std::vector<Backedge>& edges,const Poly& count) {
        auto k=variable(iteration);
        auto j=variable(fn.parameters.size()+1);
        for (const auto& writer:edges) {
            auto version=writer.versions.at(source);
            if (version==value.version) continue;
            std::vector<Poly> conditions{j,sub(sub(k,j),number(1)),sub(sub(count,k),number(1))};
            conditions.insert(conditions.end(),reader.conditions->begin(),reader.conditions->end());
            for (const auto& row:*writer.conditions) conditions.push_back(at_iteration(row,j));
            while (version!=value.version) {
                need(fuel);
                --fuel;
                auto it=writes.find(version);
                if (it==writes.end()) return false;
                const auto& store=it->second;
                if (store.length || store.index.kind!=Kind::Integer) return false;
                auto position=store.index.value;
                if (!stride(position)) return false;
                auto delta=sub(value.position,at_iteration(store.index.value,j));
                conditions.push_back(delta);
                conditions.push_back(sub({},delta));
                if (!LinearSystem(*this).inconsistent(bounds.constraints,conditions)) return false;
                conditions.resize(conditions.size()-2);
                version=store.previous;
            }
        }
        return true;
    }
    // Eliminate a local search position from an offset before exporting
    // a cell. Both endpoints must be independent of all local witnesses.
    std::optional<Cell> integer_cell(const Poly& value,const Backedge& edge) {
        if (!depends_on_local(value,edge.first_local)) return Cell{std::nullopt,value};
        for (auto id:edge.hits) {
            const auto& loc=locations.at(id);
            const auto& pos=tests.at(loc.region).start;
            for (bool reverse:{false,true}) {
                auto base=add(value,pos,!reverse);
                if (depends_on_local(base,edge.first_local)) continue;
                auto lo=reverse?sub(base,loc.upper):add(base,loc.lower);
                auto hi=reverse?sub(base,loc.lower):add(base,loc.upper);
                if (depends_on_local(lo,edge.first_local) || depends_on_local(hi,edge.first_local)) continue;
                if (lo==hi) return Cell{std::nullopt,lo};
                return Cell{std::nullopt,lo,hi};
            }
        }
        return {};
    }
    // All writing paths must target the same injective sequence of
    // positions. A path with no store preserves the loop-entry cell.
    std::optional<Write> conditional_copy(Reg id,unsigned original,unsigned before,const Poly& count,
                                         const std::vector<Backedge>& edges,
                                         const std::map<unsigned,LoopArray>& arrays) {
        Write w{original,{Kind::Integer,{}},{Kind::Element,{}}};
        w.iteration=iteration;
        w.length=count;
        for (const auto& edge:edges) {
            auto version=edge.versions.at(id);
            if (version==before) continue;
            auto it=writes.find(version);
            if (it==writes.end()) return {};
            const auto& store=it->second;
            // The same lookup can return a different offset on every
            // iteration. Never reuse that variable in a final array cell.
            if (store.length || store.index.kind!=Kind::Integer ||
                depends_on_local(store.index.value,edge.first_local)) return {};
            if (w.paths.empty()) w.index=store.index;
            if (w.index!=store.index) return {};
            // Earlier stores may only be shadowed at this exact index.
            for (auto v=store.previous;v!=before;) {
                need(fuel);
                --fuel;
                auto prev=writes.find(v);
                if (prev==writes.end() || prev->second.length || prev->second.index!=w.index) return {};
                v=prev->second.previous;
            }
            const auto& value=store.element;
            if (value.kind==Kind::Integer) {
                auto cell=integer_cell(value.value,edge);
                if (!cell) return {};
                w.paths.push_back({edge.conditions,std::move(*cell)});
                continue;
            }
            if ((value.kind!=Kind::Element && value.kind!=Kind::Interval) || value.residue) return {};
            auto position=value.position;
            if (depends_on_local(position,edge.first_local) ||
                !stride(position) || !arrays.contains(value.version)) return {};
            const auto& source=arrays.at(value.version);
            if (!source.stable && !untouched_on_paths(value,source.id,edge,edges,count)) return {};
            w.paths.push_back({edge.conditions,{source.original,value.position}});
        }
        if (w.paths.empty()) return {};
        for (const auto& edge:edges) if (edge.versions.at(id)==before)
            w.paths.push_back({edge.conditions,{original,w.index.value}});
        auto step=stride(w.index.value);
        if (!step || (*step!=1 && *step!=-1)) return {};
        w.direction=*step;
        if (*step<0) w.index.value=sub(w.index.value,sub(count,number(1)));
        return w;
    }
    // Compose an inner run with the enclosing row traversal. The start
    // of each row must move by exactly its width, with no gaps or overlap.
    std::optional<Write> rectangular_copy(Reg id,unsigned original,unsigned before,const Poly& count,
                                          const std::vector<Backedge>& edges,
                                          const std::map<unsigned,LoopArray>& arrays) {
        const auto version=edges.front().versions.at(id);
        auto it=writes.find(version);
        if (it==writes.end() || !it->second.length) return {};
        const auto& row=it->second;
        if (row.previous!=before || row.index.kind!=Kind::Integer || !row.iteration ||
            row.suffix || row.rows || !row.period.empty() || !row.paths.empty()) return {};
        const auto first=edges.front().first_local;
        for (const auto& edge:edges)
            if (edge.versions.at(id)!=version || edge.first_local!=first) return {};
        auto invariant=[&](const Poly& p) {
            return !depends_on_local(p,first) && at_iteration(p,{})==p;
        };
        auto cols=*row.length;
        if (row.iteration<first || !invariant(cols) || !nonnegative(cols,Phase::Exit,nullptr)) return {};
        auto base=at_iteration(row.index.value,{});
        if (!invariant(base)) return {};
        auto k=variable(iteration);
        auto shift=mul(k,cols);
        bool reverse=row.index.value!=add(base,shift);
        if (reverse) {
            if (row.index.value!=sub(base,shift)) return {};
            base=sub(base,mul(sub(count,number(1)),cols));
            shift=sub(row.index.value,base);
        }
        Write flat=row;
        flat.previous=original;
        flat.index.value=std::move(base);
        flat.length=mul(count,cols);
        flat.iteration=iteration;
        // A value can depend on both coordinates independently. Retain
        // the two binders only if no other inner witness can escape.
        auto layout=[&](Cell cell)->std::optional<Write> {
            if (cols.size()!=1 || !cols.begin()->first.empty() || !cols.begin()->second.isStrictlyPositive() ||
                cols.begin()->second[0]) return {};
            for (const auto& [key,coeff]:cell.expression)
                for (auto v:key) if (v>=first && v!=row.iteration) return {};
            if (reverse) cell.expression=at_iteration(cell.expression,sub(sub(count,number(1)),k));
            flat.rows=RowLayout{cols,row.iteration,std::move(cell)};
            flat.pattern.clear();
            return flat;
        };
        // A source must refer to the same immutable data across all rows.
        auto source=[&](Symbol& value,int step,const Poly& offset) {
            if ((value.kind!=Kind::Element && value.kind!=Kind::Interval) || value.residue) return false;
            auto src=arrays.find(value.version);
            if (src==arrays.end() || !src->second.stable) return false;
            value.version=src->second.original;
            value.position=sub(value.position,mul(number(step),offset));
            return true;
        };
        if (flat.pattern.empty()) {
            if (!source(flat.element,flat.direction,shift)) return {};
            if (!invariant(flat.element.position)) {
                auto pos=add(row.element.position,mul(number(flat.direction),variable(row.iteration)));
                return layout({flat.element.version,std::move(pos)});
            }
            return flat;
        }
        auto lanes=number(static_cast<int>(flat.pattern.size()));
        auto groups=floor_polynomial(shift,lanes);
        if (!groups || mul(*groups,lanes)!=shift) return {};
        // Replace the inner index with flat_index - row_offset. Only
        // export a formula if the original row variable cancels exactly.
        auto local=sub(variable(row.iteration),*groups);
        for (auto& [value,step]:flat.pattern) {
            if (value.kind==Kind::Integer) {
                auto form=at_iteration(value.value,local,row.iteration);
                if (at_iteration(form,{})!=form) {
                    if (flat.pattern.size()!=1) return {};
                    return layout({std::nullopt,value.value});
                }
                value.value=at_iteration(form,k,row.iteration);
                if (depends_on_local(value.value,first)) return {};
            } else if (!source(value,step,*groups) || !invariant(value.position)) return {};
        }
        return flat;
    }
    void summarize_branches(const State& start,const State& before,const std::vector<Backedge>& edges,
                            const Poly& count,State& done) {
        if (edges.empty()) return;
        std::map<unsigned,LoopArray> arrays;
        for (const auto& [id,s]:before) {
            if (s.kind!=Kind::Array) continue;
            auto original=get(start,id).version;
            bool stable=std::all_of(edges.begin(),edges.end(),[&](const auto& e){
                return preserves_initial(original,s.version,e.versions.at(id),count,e.conditions);
            });
            need(arrays.emplace(s.version,LoopArray{id,original,stable}).second);
            if (stable) done.at(id).version=original;
        }
        for (auto& [id,s]:done) {
            if (s.kind!=Kind::Array || arrays.at(get(before,id).version).stable) continue;
            auto w=rectangular_copy(id,get(start,id).version,get(before,id).version,count,edges,arrays);
            if (!w) w=conditional_copy(id,get(start,id).version,get(before,id).version,count,edges,arrays);
            if (w) writes.emplace(s.version,std::move(*w));
        }
    }
    // A natural loop contains the predecessors of its backedges up to
    // the header. Exclude blocks reachable from entry without the header:
    // an enclosing loop must not become part of the inner induction.
    std::map<const Block*,std::set<BlockId>> loop_blocks;
    std::map<const Function*,std::vector<std::vector<BlockId>>> incoming_edges;
    bool closes_loop(BlockId id) {
        const auto& header=frame.function->blocks[id];
        if (auto it=loop_blocks.find(&header);it!=loop_blocks.end()) return !it->second.empty();
        auto& predecessors=incoming_edges[frame.function];
        if (predecessors.empty()) {
            need(frame.function->blocks.size()<=fuel);
            fuel-=frame.function->blocks.size();
            predecessors.resize(frame.function->blocks.size());
            for (BlockId from=0;from<frame.function->blocks.size();++from)
                for (const auto& edge:frame.function->blocks[from].exit.edges)
                    predecessors[edge.target].push_back(from);
        }
        std::set<BlockId> outside,body;
        auto visit=[&](std::vector<BlockId> work,bool reverse) {
            while (!work.empty()) {
                auto block=work.back();
                work.pop_back();
                if (block==id || outside.contains(block)) continue;
                need(fuel);
                --fuel;
                if (reverse) {
                    if (!body.insert(block).second) continue;
                    const auto& incoming=predecessors[block];
                    work.insert(work.end(),incoming.begin(),incoming.end());
                } else {
                    outside.insert(block);
                    for (const auto& edge:frame.function->blocks[block].exit.edges) work.push_back(edge.target);
                }
            }
        };
        visit({0},false);
        visit(predecessors[id],true);
        if (!body.contains(header.exit.edges[0].target) || body.contains(header.exit.edges[1].target))
            body.clear();
        return !loop_blocks.emplace(&header,std::move(body)).first->second.empty();
    }
    struct LoopExit {BlockId target; State state; Bounds facts;};
    std::vector<LoopExit>* pending=nullptr;
    bool leave_loop(BlockId target,State state,bool early=false) {
        if (!pending) return entry(target,std::move(state),0,early);
        need(fuel>=state.size()+bounds.constraints.size());
        fuel-=state.size()+bounds.constraints.size();
        pending->push_back({target,std::move(state),bounds});
        return true;
    }
    void match_iteration(State actual,const State& expected,const Symbol* guard=nullptr) {
        for (auto& [id,s]:actual) {
            const auto& want=get(expected,id);
            // A retained summary must survive every continuing path.
            // An empty list is a valid base for any proposed slice.
            if ((s.kind==Kind::List || s.kind==Kind::Chunks) && want.kind==s.kind &&
                (!want.version || s.value.empty())) {
                s.version=want.version;
                s.position=want.position;
                s.stride=want.stride;
            }
            if (s.kind==Kind::Array && !frame.arguments->contains(id) && !writes.contains(want.version) &&
                !list_buffers.contains(want.version))
                s.version=want.version;
            if (guard && s.kind==Kind::Integer && want.kind==Kind::Integer &&
                same_position(s.value,want.value,Phase::Body,guard)) s.value=want.value;
        }
        need(actual==expected);
    }
    template<class Back>
    bool walk_body(const Block& header,const State& state,const Symbol& guard,Back back,
                   const std::optional<State>* sample=nullptr) {
        auto follow=[&](auto& self,BlockId target,State locals)->bool {
            if (sample && *sample) return true;
            need(++visits<=128);
            const auto& block=frame.function->blocks[target];
            if (&block==&header) return back(std::move(locals));
            if (!loop_blocks.at(&header).contains(target)) {
                // Samples propose a recurrence only for continuing paths.
                // Neither the negated guard nor the final trip count holds
                // at an early exit. Preserve the current branch constraints.
                if (sample) return false;
                return leave_loop(target,std::move(locals),true);
            }
            if (block.exit.kind==ExitKind::Branch && closes_loop(target)) {
                std::vector<LoopExit> exits;
                const auto saved=bounds;
                // Even a sample must supply its enclosing guard to the
                // inner proof, whose local guard refers to another index.
                if (sample) {
                    try {bounds.assume(sub(distance(guard),number(1)),fuel);}
                    catch (const Excluded&) {bounds=saved;return false;}
                }
                {
                    llvm::SaveAndRestore<std::vector<LoopExit>*> collect(pending,&exits);
                    llvm::SaveAndRestore<unsigned> scope(iteration,next_fresh());
                    ++fresh_serial;
                    loop(block,locals);
                }
                // Restore the outer induction variable before following
                // the continuation. Each exit retains its own path facts.
                need(!exits.empty());
                bool feasible=false;
                for (auto& exit:exits) {
                    bounds=std::move(exit.facts);
                    if (self(self,exit.target,std::move(exit.state))) feasible=true;
                }
                bounds=saved;
                return feasible;
            }
            execute(block.instructions,locals,Phase::Body,&guard);
            const auto& exit=block.exit;
            auto next=[&](const Edge& edge) {
                return self(self,edge.target,bind(edge,locals));
            };
            if (exit.kind==ExitKind::Jump) return next(exit.edges[0]);
            need(exit.kind==ExitKind::Branch);
            return split(get(locals,*exit.value),false,[&](bool truth) {
                if (!bounds.feasible(*this)) return false;
                return next(exit.edges[truth?0:1]);
            });
        };
        const auto& first=header.exit.edges[0];
        return follow(follow,first.target,bind(first,state));
    }
    struct NoSample {};
    // Observations only prioritize candidates, never justify a proof.
    std::map<const Block*,std::set<Reg>> changed;
    State branched_step(const Block& header,const State& state,const Symbol& guard,const State* expected,
                        std::vector<Backedge>& edges) {
        auto saved=bounds;
        auto first_local=next_fresh();
        std::optional<State> sample;
        bool continued=false;
        auto record=[&](State locals) {
            if (expected) {
                if (check_paths) {
                    Backedge path;
                    path.first_local=first_local;
                    for (auto [test,hit]:bounds.outcomes)
                        if (hit && !saved.outcomes.contains(test)) path.hits.push_back(test);
                    for (const auto& [id,s]:locals)
                        if (s.kind==Kind::Array) path.versions.emplace(id,s.version);
                    if (!path.versions.empty()) {
                        auto first=bounds.constraints.begin()+saved.constraints.size();
                        // A summary may combine two different iterations.
                        // Forget constraints on private witnesses rather
                        // than identifying their positions across steps.
                        auto facts=std::make_shared<std::vector<Poly>>();
                        for (;first!=bounds.constraints.end();++first)
                            if (!depends_on_local(*first,first_local)) facts->push_back(*first);
                        path.conditions=std::move(facts);
                        edges.push_back(std::move(path));
                    }
                }
                match_iteration(std::move(locals),*expected,&guard);
            } else {
                continued=true;
                for (const auto& [id,s]:locals)
                    if (s.kind==Kind::Integer && s!=get(state,id)) changed[&header].insert(id);
                // A branch such as i == cut may assign cut + 1 in
                // place of i + 1. Specialize only the proposed sample.
                for (auto& [id,s]:locals)
                    if (s.kind==Kind::Integer && !frame.arguments->contains(id) && s!=get(state,id)) {
                        // A branch can pin a search offset to a constant
                        // for this input alone. Do not fit a fixed stride
                        // to such an accidental specialization.
                        if (depends_on_local(s.value,first_local)) return false;
                        s.value=bounds.resolve(std::move(s.value));
                    }
                sample=std::move(locals);
            }
            return true;
        };
        // Samples only propose an invariant. For the symbolic step,
        // explicitly restrict every branch to reachable iterations.
        bool feasible=true;
        if (expected) {
            try {
                bounds.assume(variable(iteration),fuel);
                bounds.assume(sub(distance(guard),number(1)),fuel);
            } catch (const Excluded&) {feasible=false;}
        }
        if (feasible) walk_body(header,state,guard,record,expected?nullptr:&sample);
        bounds=std::move(saved);
        if (expected) return {};
        if (!sample && !continued) throw NoSample{};
        need(sample.has_value());
        return std::move(*sample);
    }
    // A data-dependent scan need not have a closed form in the trip
    // count. Instead quantify over the distance already traversed.
    void ranked_scan(const Block& header,const State& start,const Poly& span,bool negate,
                     Reg cursor,bool reverse,std::optional<Reg> counter,const Poly& weight) {
        auto progress=fresh_integer();
        auto remaining=sub(span,progress);
        State state=start;
        auto& current=state.at(cursor);
        current.value=add(current.value,progress,reverse);
        try {
            bounds.assume(progress,fuel);
            bounds.assume(remaining,fuel);
            if (counter) {
                auto count=fresh_integer();
                bounds.assume(count,fuel);
                bounds.assume(sub(progress,mul(weight,count)),fuel);
                auto& total=state.at(*counter);
                total.value=add(total.value,count);
            }
        } catch (const Excluded&) {throw Unsupported{};}
        // The base case is progress = count = 0. Check the guard again
        // over the entire invariant, including the final position.
        execute(header.instructions,state,Phase::Header);
        auto guard=get(state,*header.exit.value);
        if (guard.kind==Kind::NotEqual) {
            guard.kind=Kind::Order;
            if (negate) guard.value=sub({},guard.value);
        }
        need(guard.kind==Kind::Order && guard.value==remaining);
        auto back=[&](State next) {
            auto advanced=sub(integer(get(next,cursor)),integer(get(start,cursor)));
            if (reverse) advanced=sub({},advanced);
            auto holds=[&](const Poly& p){return nonnegative(p,Phase::Body,&guard);};
            need(holds(sub(sub(advanced,progress),number(1))));
            need(holds(sub(span,advanced)));
            next.at(cursor)=get(start,cursor);
            if (counter) {
                auto count=sub(integer(get(next,*counter)),integer(get(start,*counter)));
                need(holds(count) && holds(sub(advanced,mul(weight,count))));
                next.at(*counter)=get(start,*counter);
            }
            // In particular, preserve the bytes and the search limit.
            need(next==start);
            return true;
        };
        need(split(guard,false,[&](bool take) {
            if (!bounds.feasible(*this)) return false;
            if (take) return walk_body(header,state,guard,back);
            const auto& exit=header.exit.edges[1];
            return leave_loop(exit.target,bind(exit,state));
        }));
    }
    // A break can prevent one of the two samples needed to fit a
    // recurrence. Verify those steps directly, rejecting any path
    // that would need a further iteration.
    bool short_loop(const Block& header,State state,unsigned remaining) {
        execute(header.instructions,state,Phase::Header);
        auto guard=get(state,*header.exit.value);
        Symbol active{Kind::Order,distance(guard)};
        return split(active,false,[&](bool take) {
            if (!bounds.feasible(*this)) return false;
            if (!take) {
                const auto& exit=header.exit.edges[1];
                return leave_loop(exit.target,bind(exit,state),true);
            }
            need(remaining);
            return walk_body(header,state,guard,[&](State next) {
                return short_loop(header,std::move(next),remaining-1);
            });
        });
    }
    void loop(const Block& header,const State& start) {
        const auto saved=bounds;
        // Never feed an outer proof exits from a rejected candidate.
        auto reset=[&] {
            bounds=saved;
            if (pending) pending->clear();
        };
        try {
            bool proposed=false;
            try {
                fixed_loop(header,start,&proposed);
            } catch (const Unsupported&) {
                // A branch may keep the length recurrence while changing
                // one element. Recheck every path with the weaker invariant.
                if (!proposed) throw;
                reset();
                fixed_loop(header,start,nullptr);
            }
            return;
        } catch (const NoSample&) {
            reset();
            try {
                need(short_loop(header,start,2));
                bounds=saved;
                return;
            } catch (const Unsupported&) {reset();}
        } catch (const Unsupported&) {
            reset();
        }
        need(check_paths);
        State initial=start;
        execute(header.instructions,initial,Phase::Header);
        auto guard=get(initial,*header.exit.value);
        need(guard.kind==Kind::Order || guard.kind==Kind::NotEqual);
        bool negate=guard.kind==Kind::NotEqual && !nonnegative(guard.value,Phase::Entry,nullptr);
        auto span=negate?sub({},guard.value):guard.value;
        need(nonnegative(span,Phase::Entry,nullptr));
        // These are candidate roles only. Every accepted assignment must
        // prove strict descent on every reachable backedge.
        std::vector<Reg> locals;
        for (const auto& p:header.parameters)
            if (get(start,p.id).kind==Kind::Integer) locals.push_back(p.id);
        const auto& hints=changed[&header];
        std::stable_partition(locals.begin(),locals.end(),[&](Reg id){return hints.contains(id);});
        // A postcondition can combine several delimiter widths, e.g.
        // one colon and a CRLF. A multiplier only suggests an invariant:
        // prove weight * tally <= progress on every path before using it.
        std::set<std::size_t,std::greater<>> weights{1};
        auto suggest=[&](const Value& value) {
            if (!value.type.is_integer() || (value.type.is_signed() && value.bits.isNegative()) ||
                value.bits.getActiveBits()>sizeof(std::size_t)*8) return;
            auto factor=value.bits.getZExtValue();
            if (factor>1 && weights.size()<5) weights.insert(factor);
        };
        for (const auto& block:frame.function->blocks) {
            std::map<Reg,const Value*> constants;
            for (const auto& inst:block.instructions) {
                if (weights.size()>=5) break;
                if (inst.op==Op::Constant && inst.literal) constants.emplace(inst.result.id,&*inst.literal);
                if ((inst.op==Op::FindBytes || inst.op==Op::RFindBytes) && inst.literal &&
                    inst.literal->data.size()>1) weights.insert(inst.literal->data.size());
                if (inst.op==Op::Mul) {
                    if (inst.literal) suggest(*inst.literal);
                    for (auto reg:inst.operands)
                        if (auto it=constants.find(reg);it!=constants.end()) suggest(*it->second);
                }
            }
        }
        for (auto cursor:locals) for (bool reverse:{false,true}) {
            auto attempt=[&](std::optional<Reg> counter,const Poly& weight) {
                need(fuel && visits<128);
                --fuel;
                try {
                    ranked_scan(header,start,span,negate,cursor,reverse,counter,weight);
                    bounds=saved;
                    return true;
                } catch (const Unsupported&) {reset();return false;}
            };
            auto tally=[&](Reg counter) {
                for (auto weight:weights)
                    if (attempt(counter,constant(Int(width,weight)))) return true;
                return false;
            };
            for (auto counter:locals)
                if (counter!=cursor && hints.contains(counter) && tally(counter)) return;
            if (attempt(std::nullopt,number(1))) return;
            for (auto counter:locals)
                if (counter!=cursor && !hints.contains(counter) && tally(counter)) return;
        }
        throw Unsupported{};
    }
    void fixed_loop(const Block& header,const State& start,bool* proposed) {
        const auto& body=frame.function->blocks[header.exit.edges[0].target];
        const auto& done=frame.function->blocks[header.exit.edges[1].target];
        // Without ensures the loop's false edge may return directly.
        bool straight=body.exit.kind==ExitKind::Jump && &jump(body)==&header;
        need(std::set<const Block*>{&header,&body,&done}.size()==3);
        if (!check_paths && !pending && done.exit.kind!=ExitKind::Return)
            need(jump(done).exit.kind==ExitKind::Return);
        // Extend a sampled path algebraically even when the real
        // guard would be false. Samples propose a formula, never certify it.
        std::vector<Backedge> edges;
        std::optional<Kind> condition;
        bool negate=false;
        // Use the same byte origins in both samples and the symbolic step.
        // Fall back to scalar reads if the body needs arithmetic on words.
        const bool words=proposed && std::any_of(start.begin(),start.end(),[](const auto& entry) {
            return entry.second.kind==Kind::List || entry.second.kind==Kind::Chunks;
        });
        if (words) *proposed=true;
        auto step=[&](State state,Poly& gap,const State* expected=nullptr) {
            llvm::SaveAndRestore<bool> scope(track_words,words);
            execute(header.instructions,state,Phase::Header);
            auto guard=get(state,*header.exit.value);
            if (!condition) {
                condition=guard.kind;
                if (guard.kind==Kind::NotEqual)
                    negate=!nonnegative(guard.value,Phase::Entry,nullptr);
            }
            need(guard.kind==*condition);
            if (guard.kind==Kind::NotEqual) {
                // Use the positive side provisionally. Before accepting
                // the proof we must show that no step can skip zero.
                if (negate) guard.value=sub({},guard.value);
                guard.kind=Kind::Order;
            }
            gap=distance(guard);
            if (!straight) return branched_step(header,state,guard,expected,edges);
            auto next=bind(header.exit.edges[0],state);
            execute(body.instructions,next,Phase::Body,&guard);
            return bind(body.exit.edges[0],next);
        };
        Poly initial_gap,second_gap;
        auto first=step(start,initial_gap);
        auto second=step(first,second_gap);
        // Both sides of a comparison may move. Use the change of their
        // difference, and only facts available before entering the loop.
        auto delta_gap=sub(initial_gap,second_gap);
        auto advance=bounds.resolve(delta_gap);
        need(advance.size()==1 && advance.begin()->first.empty() &&
             advance.begin()->second.isStrictlyPositive() && !advance.begin()->second[0]);
        if (*condition==Kind::NotEqual) {
            need(nonnegative(initial_gap,Phase::Entry,nullptr));
            need(reduce_mod(bounds.resolve(initial_gap),advance).empty());
        }
        auto candidate=[&](const Poly& k) {
            State out=start;
            for (auto& [id,s]:out) {
                const auto& b=get(first,id);
                const auto& c=get(second,id);
                if (s.kind==Kind::Array) {
                    need(b.kind==Kind::Array && c.kind==Kind::Array &&
                         s.value==b.value && s.value==c.value);
                    // Propose carrying a prior loop's summary unchanged.
                    // match_iteration validates this on every backedge.
                    auto it=writes.find(s.version);
                    bool retained=((it!=writes.end() && it->second.iteration) || list_buffers.contains(s.version)) &&
                                  s.version==b.version && s.version==c.version;
                    if (!frame.arguments->contains(id) && !retained) s.version=++serial;
                    continue;
                }
                // A surrounding match may keep its Option live through
                // the inner loop. Verify its identity on every backedge.
                const bool list=s.kind==Kind::List || s.kind==Kind::Chunks;
                if (s==b && s==c && (!list || !s.version || frame.arguments->contains(id))) continue;
                need(s.kind==Kind::Integer || s.kind==Kind::Cursor || list);
                need(s.kind==b.kind && b.kind==c.kind && s.stop==b.stop && b.stop==c.stop);
                need(list || (s.stride==b.stride && b.stride==c.stride));
                if (list) {
                    if (proposed && b.version && b.version==c.version && b.position==c.position &&
                        b.stride==c.stride && stable_position(b.position)) {
                        *proposed=true;
                        s.stride=b.stride;
                        s.version=b.version;
                        s.position=b.position;
                    } else {
                        s.version=0;
                        s.position={};
                        s.stride={};
                    }
                }
                auto delta=sub(b.value,s.value);
                auto change=sub(sub(c.value,b.value),delta);
                auto value=add(s.value,mul(k,delta));
                if (!change.empty()) value=add(value,half(mul(mul(k,sub(k,number(1))),change)));
                s.value=std::move(value);
            }
            return out;
        };
        const auto k=variable(iteration);
        Poly gap;
        match_iteration(start,candidate({}));
        auto before=candidate(k);
        auto expected=candidate(add(k,number(1)));
        auto next=step(before,gap,&expected);
        if (straight) match_iteration(next,expected);
        // The sampled decrease must hold identically for every k.
        // In particular a changing step cannot certify termination.
        need(gap==sub(initial_gap,mul(delta_gap,k)));
        auto finish=[&](State state) {
            execute(header.instructions,state,Phase::Header);
            auto after=bind(header.exit.edges[1],state);
            // Direction-dependent loops can merge before their shared
            // postconditions. Continue each path with its own facts.
            if (check_paths || pending) {
                auto saved=bounds;
                need(leave_loop(header.exit.edges[1].target,std::move(after)));
                bounds=std::move(saved);
                return;
            }
            ensured=false;
            execute(done.instructions,after,Phase::Exit);
            if (done.exit.kind==ExitKind::Jump) {
                auto result=bind(done.exit.edges[0],after);
                execute(jump(done).instructions,result,Phase::Exit);
            }
            need(ensured);
        };
        auto complete=[&](const Poly& iterations,bool summarize) {
            auto done_state=candidate(iterations);
            if (check_paths && summarize) {
                if (straight) summarize_copy(start,before,next,iterations,done_state);
                else summarize_branches(start,before,edges,iterations,done_state);
            }
            finish(std::move(done_state));
        };
        bool forward=nonnegative(initial_gap,Phase::Exit,nullptr);
        if (advance==number(1)) {
            complete(initial_gap,forward);
            if (!forward) finish(start);
            return;
        }
        // On the nonnegative path the least t with advance*t >= initial_gap
        // satisfies 0 <= advance*t - initial_gap < advance, including initial_gap=0.
        const auto saved=bounds;
        auto exit_path=[&](bool nonnegative_gap) {
            if (!bounds.feasible(*this)) return false;
            if (!nonnegative_gap) {finish(start);return true;}
            complete(trip_count(initial_gap,advance,true),true);
            return true;
        };
        if (forward) need(exit_path(true));
        else need(split(Symbol{Kind::Order,add(initial_gap,number(1))},false,exit_path));
        bounds=saved;
    }
    // Two literal markers on the same buffer can share bytes. A match
    // of both requires at least their combined length minus the largest
    // possible overlap. Keep the individual bound if the scan is costly.
    Poly match_room(const Symbol& test) {
        const auto& edge=tests.at(test.version);
        if (edge.anywhere || !edge.literal) return test.value;
        std::size_t extra=0;
        for (auto [id,matched]:bounds.matches) {
            const auto& other=tests.at(id);
            if (!matched || edge.source!=other.source || !other.literal || edge.suffix==other.suffix) continue;
            const auto& a=edge.literal->data.bytes();
            const auto& b=other.literal->data.bytes();
            auto n=std::min(a.size(),b.size());
            if (n>fuel) continue;
            auto work=std::uint64_t(n)*(n+1)/2;
            if (work>fuel) continue;
            fuel-=work;
            auto overlap=edge.suffix?marker_overlap(b,a):marker_overlap(a,b);
            extra=std::max(extra,b.size()-overlap);
        }
        return sub(test.value,constant(Int(width,extra)));
    }
    // Root requires keep only the true paths. A branch must cover both
    // outcomes, including the two possible signs of a nonzero difference.
    static bool single_requirement(const Symbol& test) {
        // Only != has two true paths (negative and positive difference).
        return test.kind==Kind::Order || test.kind==Kind::Equality ||
               test.kind==Kind::Match || test.kind==Kind::Mismatch;
    }
    template<class Next>
    bool split(const Symbol& test,bool require_true,Next next) {
        std::optional<Bounds> saved;
        if (!require_true || !single_requirement(test)) saved.emplace(bounds);
        bool feasible=false;
        auto follow=[&](bool truth,const Poly& constraint,const Poly* second=nullptr) {
            if (require_true && !truth) return;
            if (saved) bounds=*saved;
            try {
                bounds.assume(constraint,fuel);
                if (second) {
                    bounds.assume(*second,fuel);
                    bounds.equalities.push_back(constraint);
                }
            } catch (const Excluded&) {
                return;
            }
            if (test.kind==Kind::Match || test.kind==Kind::Mismatch) {
                bool hit=truth==(test.kind==Kind::Match);
                bool anywhere=tests.at(test.version).anywhere;
                if (auto it=locations.find(test.version);it!=locations.end()) {
                    const auto& loc=it->second;
                    if (!hit && loc.guaranteed) return;
                    auto [prior,inserted]=bounds.outcomes.emplace(test.version,hit);
                    if (!inserted && prior->second!=hit) return;
                    if (hit) {
                        const auto& pos=tests.at(loc.region).start;
                        try {
                            bounds.assume(sub(pos,loc.lower),fuel);
                            bounds.assume(sub(loc.upper,pos),fuel);
                        } catch (const Excluded&) {return;}
                        bounds.regions.push_back(loc.region);
                        if (loc.excluded) bounds.searches.emplace_back(loc.excluded,false);
                    } else {
                        // An empty needle always matches a valid window.
                        try {bounds.assume(sub(tests.at(test.version).length,number(1)),fuel);}
                        catch (const Excluded&) {return;}
                    }
                } else if (hit && !anywhere) bounds.regions.push_back(test.version);
                auto& facts=anywhere?bounds.searches:bounds.matches;
                facts.emplace_back(test.version,hit);
            }
            if (next(truth)) feasible=true;
        };
        if (test.kind==Kind::Match || test.kind==Kind::Mismatch) {
            // A mismatch also occurs for long buffers with different
            // contents. Only a successful test implies a length bound.
            follow(test.kind==Kind::Match,match_room(test));
            follow(test.kind==Kind::Mismatch,{});
            return feasible;
        }
        auto negative=sub({},test.value);
        if (test.kind==Kind::Order) {
            follow(true,sub(test.value,number(1)));
            follow(false,negative);
        } else {
            need(test.kind==Kind::Equality || test.kind==Kind::NotEqual);
            bool equal=test.kind==Kind::Equality;
            follow(equal,test.value,&negative);
            follow(!equal,sub(test.value,number(1)));
            follow(!equal,sub(negative,number(1)));
        }
        return feasible;
    }
    unsigned visits=0;
    bool entry(BlockId id,State state,std::size_t offset=0,bool leaving=false) {
        llvm::SaveAndRestore<std::size_t> path(consumed);
        need(++visits<=128);
        const auto& block=frame.function->blocks[id];
        const auto& exit=block.exit;
        if (!offset && exit.kind==ExitKind::Branch && closes_loop(id)) {
            if (!bounds.feasible(*this)) return false;
            // A break can keep the earlier iteration variable live in
            // both path constraints and expressions after the loop.
            llvm::SaveAndRestore<unsigned> scope(iteration,next_fresh());
            ++fresh_serial;
            loop(block,state);
            return true;
        }
        // Evaluate each clause before assuming it. A later requirement
        // cannot justify a call that already happened in this block.
        auto tail=std::span(block.instructions).subspan(offset);
        auto end=tail.begin();
        for (;;) {
            auto begin=end;
            end=std::find_if(begin,tail.end(),[](const auto& inst){
                return inst.op==Op::Require || inst.op==Op::Slice || inst.op==Op::DecodeUtf8 ||
                       inst.op==Op::ReadBE || inst.op==Op::ReadLE || inst.op==Op::TryConvert;
            });
            execute(tail.subspan(begin-tail.begin(),end-begin),state,
                    leaving && !check_paths?Phase::Exit:Phase::Entry);
            if (end==tail.end() || end->op==Op::Require) break;
            need(fuel);
            --fuel;
            if (end->op==Op::DecodeUtf8) {
                const auto& input=get(state,end->operands[0]);
                if (auto known=decode_utf8(input,Phase::Entry,nullptr)) {
                    need(state.emplace(end->result.id,std::move(*known)).second);
                    ++end;
                    continue;
                }
                // A negative witness denotes success. Otherwise every byte
                // position is a possible first error. Reuse this outcome
                // only for equal byte sequences on this execution path.
                auto error=fresh_integer();
                bounds.assume(sub(sub(input.value,number(1)),error),fuel);
                return split({Kind::Order,add(error,number(1))},false,[&](bool invalid) {
                    need(fuel>=state.size());
                    fuel-=state.size();
                    utf8_views.push_back({input,invalid?std::optional<Poly>(error):std::nullopt});
                    auto feasible=entry(id,state,offset+(end-tail.begin()),leaving);
                    utf8_views.pop_back();
                    return feasible;
                });
            }
            if (end->op==Op::ReadBE || end->op==Op::ReadLE || end->op==Op::TryConvert) {
                const auto& input=get(state,end->operands[0]);
                auto value=end->op==Op::TryConvert ? try_integer(*end,input,Phase::Entry,nullptr)
                    : read_integer(*end,state,input,Phase::Entry,nullptr);
                if (value.kind==Kind::Order || value.kind==Kind::Equality) {
                    // Re-evaluate the operation on each path. Only success has a payload.
                    return split(value,false,[&](bool) {
                        need(fuel>=state.size());
                        fuel-=state.size();
                        return entry(id,state,offset+(end-tail.begin()),leaving);
                    });
                }
                need(state.emplace(end->result.id,std::move(value)).second);
                ++end;
                continue;
            }
            // Both bounds can be valid even when their order is unknown.
            // Check the empty and nonempty continuations independently.
            auto plan=selection(*end,state,Phase::Entry,nullptr);
            bool forward=nonnegative(plan.distance,Phase::Entry,nullptr);
            if (!forward && !nonnegative(sub({},plan.distance),Phase::Entry,nullptr)) {
                return split({Kind::Order,plan.distance},false,[&](bool positive) {
                    need(fuel>=state.size());
                    fuel-=state.size();
                    auto branch=state;
                    need(branch.emplace(end->result.id,slice(plan,positive,true)).second);
                    return entry(id,std::move(branch),offset+(end-tail.begin())+1,leaving);
                });
            }
            need(state.emplace(end->result.id,slice(std::move(plan),forward,true)).second);
            ++end;
        }
        if (end!=tail.end()) {
            // The continuation may consume the register map. Keep the
            // predicate itself alive until split finishes inspecting it.
            const auto test=get(state,end->operands[0]);
            return split(test,true,[&](bool) {
                need(fuel>=state.size());
                fuel-=state.size();
                return entry(id,single_requirement(test)?std::move(state):state,
                             offset+(end-tail.begin())+1,leaving);
            });
        }
        if ((check_paths || leaving) && exit.kind==ExitKind::Return) {
            if (calls) need(consumed==calls->descriptions.size());
            return bounds.feasible(*this);
        }
        need(exit.kind==ExitKind::Jump || exit.kind==ExitKind::Branch);
        auto follow=[&](bool truth) {
            const auto& edge=exit.edges[truth?0:1];
            return entry(edge.target,bind(edge,state),0,leaving);
        };
        if (exit.kind==ExitKind::Jump) return follow(true);
        return split(get(state,*exit.value),false,follow);
    }

public:
    std::vector<Value>* replay_hint=nullptr;
    bool retry_exact=false;
    Induction(const Function& f,const VerifiedModule& m,bool paths,bool expand,ProofAccess* trace)
        :fn(f),module(m),check_paths(paths),expand_calls(expand),observed(trace) {}
    void verify(const HeaderCalls* plan=nullptr) {
        calls=plan;
        need(check_paths || (fn.result.is_integer() && frame.function->blocks.size()>=5));
        for (unsigned i=0;i<fn.parameters.size();++i) {
            const auto& p=fn.parameters[i];
            if (check_paths && proof_list(p.type)) {
                auto n=variable(i);
                bounds.assume(n,fuel);
                bounds.assume(sub(constant(Int(width,maximum_list_elements)),n),fuel);
                inputs.emplace(p.id,Symbol{Kind::List,n,{},{},++serial});
                const auto& element=p.type.sequence_element();
                if (element.is_product()) {
                    auto owner=serial;
                    for (const auto& field:element.elements) {
                        columns[owner].push_back(++serial);
                        column_owner.emplace(serial,owner);
                        list_inputs.emplace(serial,ListInput{field,n});
                    }
                } else list_inputs.emplace(serial,ListInput{element,std::move(n)});
                continue;
            }
            if (check_paths && p.type.is_blob()) {
                // The input variable denotes byte_length(), never contents.
                // The blob ceiling is PTRDIFF_MAX-1 on each target.
                auto n=variable(i);
                bounds.assume(n,fuel);
                bounds.assume(sub(constant(Int::getSignedMaxValue(64)-1),n),fuel);
                inputs.emplace(p.id,Symbol{Kind::Array,std::move(n),{},{},++serial});
                byte_inputs.emplace(serial,get(inputs,p.id).value);
                if (p.type.is_text()) utf8_views.push_back({get(inputs,p.id),{}});
                continue;
            }
            if (check_paths && p.type.is_array()) {
                inputs.emplace(p.id,array(p.type));
                continue;
            }
            need(p.type.is_integer());
            auto x=variable(i);
            if (p.type.is_fixed_integer()) {
                auto [low,high]=limits(p.type);
                bounds.assume(sub(x,low),fuel);
                bounds.assume(sub(high,x),fuel);
            }
            inputs.emplace(p.id,Symbol{Kind::Integer,std::move(x)});
        }
        need(entry(0,inputs));
    }
};
}

bool prove_induction(const VerifiedModule& module,const Function& fn,bool check_paths,
                     const HeaderCalls* calls,std::vector<Value>* hint,ProofAccess* observed) {
    if (calls) {
        try {
            Induction(fn,module,true,true,observed).verify(calls);
            return true;
        } catch (const Unsupported&) {return false;}
    }
    Induction proof(fn,module,check_paths,false,observed);
    proof.replay_hint=hint;
    try {
        proof.verify();
        return true;
    } catch (const Unsupported&) {
        if (!proof.retry_exact) return false;
    }
    // Retry from the original assumptions. An unsuccessful induction
    // must not contribute any partial facts to exact execution.
    try {
        Induction(fn,module,check_paths,true,observed).verify();
        return true;
    } catch (const Unsupported&) {
        return false;
    }
}
}
