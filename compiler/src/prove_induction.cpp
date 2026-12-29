#include "prove.hpp"
#include "iteration_site.hpp"
#include <algorithm>
#include <map>
#include <optional>
#include <set>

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

enum class Kind { Integer, Order, Equality, Cursor, Next, Present, Pair };
struct Symbol {
    Kind kind;
    Poly value; // integer, comparison difference, or cursor position
    Poly stop{};
    int stride=0;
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

enum class Phase { Entry, Header, Body, Exit };
class Induction:Ring {
    const Function& fn;
    const VerifiedModule& module;
    State inputs;
    std::optional<Poly> required;
    bool ensured=false;
    const Block& jump(const Block& b) const {
        need(b.exit.kind==ExitKind::Jump);
        return fn.blocks[b.exit.edges[0].target];
    }
    State bind(const Edge& edge,const State& state) const {
        State out=inputs;
        const auto& params=fn.blocks[edge.target].parameters;
        for (std::size_t j=0;j<params.size();++j)
            out.emplace(params[j].id,get(state,edge.arguments[j]));
        return out;
    }
    // A unit stride cannot overshoot the bound on a nonempty integer
    // range. Its successor is used only on the matching Some branch.
    Symbol range(const Instruction& inst,const State& state,Phase phase) {
        const auto& callee=module.function(inst.callee);
        need(detail::iteration_core(callee));
        const auto& args=inst.operands;
        if (phase==Phase::Entry && callee.result.nominal=="Range" && args.size()==3) {
            need(callee.parameters[0].type.is_big_integer());
            const auto& step=integer(get(state,args[2]));
            int stride=step==number(1)?1:-1;
            need(step==number(stride));
            return {Kind::Cursor,integer(get(state,args[0])),integer(get(state,args[1])),stride};
        }
        need(phase==Phase::Header && args.size()==1 && callee.result.nominal=="Option");
        auto cursor=get(state,args[0]);
        need(cursor.kind==Kind::Cursor);
        cursor.kind=Kind::Next;
        return cursor;
    }
    Poly literal(const Value& v) {
        need(v.type.is_integer() && v.bits.getBitWidth()<width);
        return constant(v.type.is_signed()?v.bits.sext(width):v.bits.zext(width));
    }
    void execute(const Block& block,State& state,Phase phase,const Symbol* guard=nullptr) {
        for (const auto& inst:block.instructions) {
            need(fuel);
            --fuel;
            auto op=inst.op;
            auto put=[&](Symbol s){need(state.emplace(inst.result.id,std::move(s)).second);};
            if (op==Op::Constant) {put({Kind::Integer,literal(*inst.literal)});continue;}
            if (op==Op::Call) {put(range(inst,state,phase));continue;}
            need(!inst.operands.empty());
            const auto& a=get(state,inst.operands[0]);
            if (op==Op::IsVariant) {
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
                    put({Kind::Cursor,add(a.value,number(a.stride)),a.stop,a.stride});
                }
            } else if (op==Op::Require) {
                // One affine inequality g >= 0. If g has a nonzero linear
                // coefficient, some integer input satisfies it.
                need(phase==Phase::Entry && !required && a.kind==Kind::Order);
                required=sub(a.value,number(1));
                bool linear=false;
                for (const auto& [key,v]:*required) {
                    need(key.size()<=1);
                    if (!key.empty()) linear=true;
                }
                need(linear || nonnegative_constant(*required));
            } else if (op==Op::Ensure || op==Op::Assert) {
                if (a.kind==Kind::Order && phase==Phase::Body && guard)
                    need(nonnegative_constant(sub(a.value,distance(*guard))));
                else need(a.kind==Kind::Equality && a.value.empty());
                if (op==Op::Ensure) {
                    need(phase==Phase::Exit);
                    ensured=true;
                }
            } else if (op==Op::Neg) {
                need(inst.result.type.is_big_integer());
                put({Kind::Integer,sub({},integer(a))});
            } else {
                need(inst.literal || inst.operands.size()==2);
                const auto& lhs=integer(a);
                auto rhs=inst.literal?literal(*inst.literal):integer(get(state,inst.operands[1]));
                if (is_ordering(op)) {
                    // Store every order test as a strict positive difference.
                    auto gap=(op==Op::Less || op==Op::LessEqual)?sub(rhs,lhs):sub(lhs,rhs);
                    if (op==Op::LessEqual || op==Op::GreaterEqual) gap=add(gap,number(1));
                    put({Kind::Order,std::move(gap)});
                } else if (op==Op::Equal) put({Kind::Equality,sub(lhs,rhs)});
                else {
                    need(inst.result.type.is_big_integer());
                    need(op==Op::Add || op==Op::Sub || op==Op::Mul);
                    put({Kind::Integer,op==Op::Mul?mul(lhs,rhs):add(lhs,rhs,op==Op::Sub)});
                }
            }
        }
    }
    Poly distance(const Symbol& test) {
        if (test.kind==Kind::Order) return test.value;
        need(test.kind==Kind::Present);
        return test.stride==1?sub(test.stop,test.value):sub(test.value,test.stop);
    }

public:
    Induction(const Function& f,const VerifiedModule& m):fn(f),module(m) {}
    void verify() {
        need(fn.result.is_big_integer() && fn.blocks.size()==5);
        for (unsigned i=0;i<fn.parameters.size();++i) {
            need(fn.parameters[i].type.is_big_integer());
            inputs.emplace(fn.parameters[i].id,Symbol{Kind::Integer,variable(i)});
        }
        const auto& entry=fn.blocks.front();
        const auto& header=jump(entry);
        need(header.exit.kind==ExitKind::Branch);
        const auto& body=fn.blocks[header.exit.edges[0].target];
        const auto& done=fn.blocks[header.exit.edges[1].target];
        const auto& exit=jump(done);
        need(&jump(body)==&header && exit.exit.kind==ExitKind::Return);
        need(std::set<const Block*>{&entry,&header,&body,&done,&exit}.size()==5);
        State initial=inputs;
        execute(entry,initial,Phase::Entry);
        auto start=bind(entry.exit.edges[0],initial);
        // Extend the straight-line step algebraically even when the real
        // guard would be false. Samples propose a formula, never certify it.
        auto step=[&](State state,Poly& gap) {
            execute(header,state,Phase::Header);
            const auto& guard=get(state,*header.exit.value);
            gap=distance(guard);
            auto next=bind(header.exit.edges[0],state);
            execute(body,next,Phase::Body,&guard);
            return bind(body.exit.edges[0],next);
        };
        Poly count,unused;
        auto first=step(start,count);
        auto second=step(first,unused);
        auto candidate=[&](const Poly& k) {
            State out=start;
            for (auto& [id,s]:out) {
                const auto& b=get(first,id);
                const auto& c=get(second,id);
                need(s.kind==Kind::Integer || s.kind==Kind::Cursor);
                need(s.kind==b.kind && b.kind==c.kind && s.stop==b.stop && b.stop==c.stop &&
                     s.stride==b.stride && b.stride==c.stride);
                auto delta=sub(b.value,s.value);
                auto change=sub(sub(c.value,b.value),delta);
                auto value=add(s.value,mul(k,delta));
                if (!change.empty()) value=add(value,half(mul(mul(k,sub(k,number(1))),change)));
                s.value=std::move(value);
            }
            return out;
        };
        const auto k=variable(fn.parameters.size());
        Poly gap;
        need(candidate({})==start);
        auto next=step(candidate(k),gap);
        need(next==candidate(add(k,number(1))));
        // The guard is exactly count-k > 0. Thus the first failing
        // iteration is max(0,count), even for an initially empty loop.
        need(gap==sub(count,k));
        auto finish=[&](State state) {
            execute(header,state,Phase::Header);
            auto after=bind(header.exit.edges[1],state);
            execute(done,after,Phase::Exit);
            auto result=bind(done.exit.edges[0],after);
            execute(exit,result,Phase::Exit);
            need(ensured);
        };
        finish(candidate(count));
        if (!nonnegative_constant(count) && !(required && nonnegative_constant(sub(count,*required))))
            finish(start);
    }
};
}

bool prove_induction(const VerifiedModule& module,const Function& fn) {
    try {
        Induction(fn,module).verify();
        return true;
    } catch (const Unsupported&) {
        return false;
    }
}
}
