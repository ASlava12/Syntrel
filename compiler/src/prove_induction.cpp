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

enum class Kind { Integer, Order, Equality, NotEqual, Cursor, Next, Present, Pair };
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
        return bind(fn,inputs,edge,state);
    }
    // A unit stride cannot overshoot the bound on a nonempty integer
    // range. Its successor is used only on the matching Some branch.
    Symbol range(const Function& callee,const Instruction& inst,const State& state,Phase phase) {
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
    // All facts are nonnegative on this path. An obligation follows
    // when subtracting a subset leaves a nonnegative constant. Never
    // assume a helper's contract to establish its own validity.
    bool nonnegative(const Poly& goal,Phase phase,const Symbol* guard) {
        if (nonnegative_constant(goal)) return true;
        std::vector<Poly> facts;
        if (required) facts.push_back(*required);
        if (phase==Phase::Body || phase==Phase::Header)
            facts.push_back(variable(fn.parameters.size()));
        if (guard) facts.push_back(sub(distance(*guard),number(1)));
        for (unsigned mask=1;mask<(1u<<facts.size());++mask) {
            auto rest=goal;
            for (std::size_t i=0;i<facts.size();++i)
                if (mask&(1u<<i)) rest=sub(std::move(rest),facts[i]);
            if (nonnegative_constant(rest)) return true;
        }
        return false;
    }
    bool decide(const Symbol& test,Phase phase,const Symbol* guard) {
        if (test.kind==Kind::Equality || test.kind==Kind::NotEqual) {
            if (test.value.empty()) return test.kind==Kind::Equality;
            need(nonnegative(sub(test.value,number(1)),phase,guard) ||
                 nonnegative(sub(number(-1),test.value),phase,guard));
            return test.kind==Kind::NotEqual;
        }
        need(test.kind==Kind::Order);
        if (nonnegative(sub(test.value,number(1)),phase,guard)) return true;
        need(nonnegative(sub({},test.value),phase,guard));
        return false;
    }
    Symbol call(const Instruction& inst,const State& caller,Phase phase,const Symbol* guard,unsigned depth) {
        const auto& callee=module.function(inst.callee);
        if (detail::iteration_core(callee)) return range(callee,inst,caller,phase);
        need(depth<32 && callee.result.is_big_integer());
        need(fuel>=callee.parameters.size());
        fuel-=callee.parameters.size();
        State args;
        for (std::size_t i=0;i<callee.parameters.size();++i) {
            const auto& p=callee.parameters[i];
            need(p.type.is_big_integer());
            args.emplace(p.id,get(caller,inst.operands[i]));
        }
        // MIR register IDs are local. Only the argument polynomials and
        // facts at the call site cross into this frame.
        State locals=args;
        BlockId id=0;
        std::set<BlockId> seen;
        for (;;) {
            need(fuel && seen.insert(id).second);
            --fuel;
            const auto& block=callee.blocks[id];
            execute(block,locals,phase,guard,depth+1);
            const auto& exit=block.exit;
            if (exit.kind==ExitKind::Return)
                return {Kind::Integer,integer(get(locals,*exit.value))};
            need(exit.kind==ExitKind::Jump || exit.kind==ExitKind::Branch);
            // Unknown branch outcomes must fail induction, even when
            // both sample iterations happened to take the same edge.
            bool take_false=exit.kind==ExitKind::Branch && !decide(get(locals,*exit.value),phase,guard);
            const auto& edge=exit.edges[take_false?1:0];
            locals=bind(callee,args,edge,locals);
            id=edge.target;
        }
    }
    void execute(const Block& block,State& state,Phase phase,const Symbol* guard=nullptr,unsigned depth=1) {
        for (const auto& inst:block.instructions) {
            need(fuel);
            --fuel;
            auto op=inst.op;
            auto put=[&](Symbol s){need(state.emplace(inst.result.id,std::move(s)).second);};
            if (op==Op::Constant) {
                if (inst.result.type.kind==TypeKind::Bool)
                    put({Kind::Order,number(!inst.literal->bits.isZero())});
                else put({Kind::Integer,literal(*inst.literal)});
                continue;
            }
            if (op==Op::Call) {put(call(inst,state,phase,guard,depth));continue;}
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
            } else if (op==Op::Require && depth==1) {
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
            } else if (op==Op::Require || op==Op::Ensure || op==Op::Assert) {
                need(decide(a,phase,guard));
                if (op==Op::Ensure && depth==1) {
                    need(phase==Phase::Exit);
                    ensured=true;
                }
            } else if (op==Op::Not) {
                if (a.kind==Kind::Order) put({Kind::Order,sub(number(1),a.value)});
                else {
                    need(a.kind==Kind::Equality || a.kind==Kind::NotEqual);
                    put({a.kind==Kind::Equality?Kind::NotEqual:Kind::Equality,a.value});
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
                } else if (op==Op::Equal || op==Op::NotEqual) {
                    put({op==Op::Equal?Kind::Equality:Kind::NotEqual,sub(lhs,rhs)});
                } else {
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
