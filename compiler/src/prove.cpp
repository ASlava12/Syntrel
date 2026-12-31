#include "prove.hpp"
#include "iteration_site.hpp"
#include "lang/interpreter.hpp"
#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>

namespace lang {
std::size_t marker_overlap(std::string_view head,std::string_view tail) {
    auto n=std::min(head.size(),tail.size());
    while (n && head.substr(head.size()-n)!=tail.substr(0,n)) --n;
    return n;
}
namespace {
constexpr std::size_t max_cases=65536;
// Only concrete counterexamples materialize array values. Symbolic
// proofs use the type extent even for much larger arrays.
constexpr std::size_t max_probe_extent=256;

[[noreturn]] void unknown(const Span& site,const std::string& reason) {
    throw Diagnostic("E_PROOF_UNKNOWN","not proved: "+reason,site);
}

bool scalar(const Type& type) {
    return type.is_integer() || type.kind==TypeKind::Bool || type.kind==TypeKind::Unit;
}

// These closed calls are evaluated by the same interpreter as replay.
// Keep the whitelist local so new core operations need an explicit review.
bool range_operation(const Function& f) {
    if (!detail::iteration_core(f)) return false;
    const bool factory=f.result.nominal=="Range" && f.parameters.size()==3;
    const bool next=f.parameters.size()==1 && f.parameters.front().type.nominal=="Range" &&
        f.result.nominal=="Option";
    if (!factory && !next) return false;
    for (const auto& block:f.blocks) for (const auto& inst:block.instructions) {
        switch (inst.op) {
        case Op::Constant: case Op::Greater: case Op::GreaterEqual: case Op::LessEqual:
        case Op::NotEqual: case Op::Assert: case Op::Project: case Op::Product:
        case Op::Tuple: case Op::RangeAdvance: case Op::MakeVariant: break;
        default: unknown(inst.span,"unsupported range operation");
        }
    }
    return true;
}

// With only order tests, every execution is invariant under a strictly
// increasing renaming fixing the literals. At most n distinct argument
// values occur in each open interval. Keep n representatives or the whole
// interval if shorter. Work in a wider signed domain even for UInt.
std::vector<Value> representatives(const Function& f,const Type& type,const std::vector<const Function*>& reachable) {
    unsigned n=0,width=32;
    for (const auto& p:f.parameters) if (p.type==type) ++n;
    if (type.bits>4096) unknown(f.span,"integer input width exceeds 4096 bits");
    if (type.is_fixed_integer()) width=std::max(width,type.bits+2);
    std::vector<llvm::APInt> points;
    bool symmetric=false;
    for (auto* target:reachable) for (const auto& block:target->blocks) for (const auto& inst:block.instructions) {
        if (inst.op==Op::Neg && inst.result.type==type && type.is_big_integer()) symmetric=true;
        // MIR may carry an immediate on the comparison itself.
        if (!inst.literal || inst.literal->type!=type) continue;
        const auto& bits=inst.literal->bits;
        if (bits.getBitWidth()>4096 || points.size()>=1024)
            unknown(inst.span,"integer literal budget exceeded");
        width=std::max(width,bits.getBitWidth()+8);
        points.push_back(bits);
    }
    for (auto& x:points) x=type.is_signed()?x.sext(width):x.zext(width);
    // With arbitrary precision negation, preserve the order of absolute
    // values as well as signs. Mirror each positive representative.
    if (symmetric) {
        for (auto& x:points) if (x.isNegative()) x=-x;
        points.emplace_back(width,0);
    }
    std::sort(points.begin(),points.end(),[](const auto& x,const auto& y){return x.slt(y);});
    points.erase(std::unique(points.begin(),points.end()),points.end());
    llvm::APInt start(width,0);
    auto end=llvm::APInt::getSignedMaxValue(width);
    if (type.is_fixed_integer()) {
        if (type.is_signed()) {
            start=llvm::APInt::getSignedMinValue(type.bits).sext(width);
            end=llvm::APInt::getSignedMaxValue(type.bits).sext(width);
        } else end=llvm::APInt::getMaxValue(type.bits).zext(width);
    } else if (!symmetric && !points.empty()) start=points.front()-n;
    std::vector<Value> values;
    auto add=[&](const llvm::APInt& x) {
        if (symmetric && !x.isZero()) values.push_back(Value::big_integer(-x));
        values.push_back(type.is_big_integer()?Value::big_integer(x):Value::integer(type,x.trunc(type.bits)));
    };
    for (const auto& point:points) {
        for (unsigned i=0;i<n && start.slt(point);++i,++start) add(start);
        add(point);
        start=point+1;
    }
    for (unsigned i=0;i<n && start.sle(end);++i,++start) add(start);
    return values;
}

bool comparison(Op op,const llvm::APInt& a,const llvm::APInt& b) {
    switch (op) {
    case Op::Equal: return a==b;
    case Op::NotEqual: return a!=b;
    case Op::Less: return a.slt(b);
    case Op::LessEqual: return a.sle(b);
    case Op::Greater: return a.sgt(b);
    case Op::GreaterEqual: return a.sge(b);
    default: throw std::logic_error("expected a comparison");
    }
}

// Specialize an integer only if every omitted interval must fail a root
// require before any operation that could trap. Other inputs are unknown.
// A known integer is the selected input, a literal, or (for Int) their
// negation. Cuts at both signs of each literal and at zero therefore
// preserve every comparison, including x versus -x.
using Specializations=std::vector<std::vector<Value>>;
class InputIntervals {
    using Int=llvm::APInt;
    static constexpr unsigned width=514;
    const Function& fn;
    unsigned fuel=100000;
    using Registers=std::map<Reg,Int>;

    static bool supported(const Value& v) {
        return (v.type.is_integer() || v.type.kind==TypeKind::Bool) && v.bits.getBitWidth()<512;
    }
    static Int extend(const Value& v) {
        return v.type.is_signed()?v.bits.sext(width):v.bits.zext(width);
    }
    bool possible(Reg input,const Int& sample) {
        std::vector<std::pair<BlockId,Registers>> pending{{0,{}}};
        while (!pending.empty()) {
            if (!fuel) return true;
            --fuel;
            auto [id,known]=std::move(pending.back());
            pending.pop_back();
            known.emplace(input,sample);
            const auto& block=fn.blocks[id];
            bool excluded=false;
            for (const auto& inst:block.instructions) {
                if (!fuel) return true;
                --fuel;
                auto op=inst.op;
                auto out=inst.result.id;
                if (op==Op::Constant) {
                    if (supported(*inst.literal)) known.emplace(out,extend(*inst.literal));
                } else if (op==Op::Require) {
                    if (auto it=known.find(inst.operands[0]);it!=known.end() && it->second.isZero()) {
                        excluded=true;
                        break;
                    }
                } else if (op==Op::Neg && inst.result.type.is_big_integer()) {
                    if (auto it=known.find(inst.operands[0]);it!=known.end())
                        known.emplace(out,-it->second);
                } else if (op==Op::Not) {
                    if (auto it=known.find(inst.operands[0]);it!=known.end())
                        known.emplace(out,Int(width,it->second.isZero()));
                } else if (is_ordering(op) || op==Op::Equal || op==Op::NotEqual) {
                    auto left=known.find(inst.operands[0]);
                    if (left==known.end()) continue;
                    Int right;
                    if (inst.literal) {
                        if (!supported(*inst.literal)) continue;
                        right=extend(*inst.literal);
                    } else {
                        auto it=known.find(inst.operands[1]);
                        if (it==known.end()) continue;
                        right=it->second;
                    }
                    known.emplace(out,Int(width,comparison(op,left->second,right)));
                } else return true;
            }
            if (excluded) continue;
            if (block.exit.edges.empty()) return true;
            for (std::size_t k=0;k<block.exit.edges.size();++k) {
                if (block.exit.kind==ExitKind::Branch) {
                    auto it=known.find(*block.exit.value);
                    if (it!=known.end() && it->second.isZero()!=(k==1)) continue;
                }
                const auto& edge=block.exit.edges[k];
                Registers next;
                if (edge.arguments.size()>fuel || pending.size()>=256) return true;
                fuel-=edge.arguments.size();
                const auto& params=fn.blocks[edge.target].parameters;
                for (std::size_t j=0;j<params.size();++j)
                    if (auto it=known.find(edge.arguments[j]);it!=known.end())
                        next.emplace(params[j].id,it->second);
                pending.emplace_back(edge.target,std::move(next));
            }
        }
        return false;
    }

public:
    explicit InputIntervals(const Function& f):fn(f) {}
    bool excludes(Reg input,const Value& sample) {
        return supported(sample) && !possible(input,extend(sample));
    }
    std::vector<Value> domain(const Binding& p,std::size_t limit) {
        const auto& t=p.type;
        if (!t.is_integer() || t.bits>=512 || !fuel) return {};
        // Artificial endpoints lie farther than limit from all supported
        // literals. A surviving unbounded tail always exceeds the budget.
        auto end=Int::getOneBitSet(width,512),start=-end;
        if (t.is_fixed_integer()) {
            end=Int::getOneBitSet(width,t.bits-t.is_signed());
            start=t.is_signed()?-end:Int(width,0);
        }
        std::vector<Int> cuts{start,end};
        auto split=[&](const Int& x) {
            cuts.push_back(x);
            cuts.push_back(x+1);
        };
        if (t.is_big_integer()) split(Int(width,0));
        for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
            if (!inst.literal || inst.literal->type!=t || !supported(*inst.literal)) continue;
            if (cuts.size()>1024) return {};
            auto n=extend(*inst.literal);
            split(n);
            if (t.is_big_integer()) split(-n);
        }
        std::sort(cuts.begin(),cuts.end(),[](const auto& a,const auto& b){return a.slt(b);});
        cuts.erase(std::unique(cuts.begin(),cuts.end()),cuts.end());
        std::vector<Value> out;
        for (std::size_t i=1;i<cuts.size();++i) {
            if (!possible(p.id,cuts[i-1])) continue;
            if ((cuts[i]-cuts[i-1]).ugt(limit-out.size())) return {};
            for (auto x=cuts[i-1];x.slt(cuts[i]);++x)
                out.push_back(t.is_big_integer()?Value::big_integer(x):Value::integer(t,x.trunc(t.bits)));
        }
        return out;
    }
};

// Abstract values are finite sets of affine forms. Joining by union and
// combining every pair may introduce spurious cuts, never omit a real one.
// Coupled tests are projected together to preserve correlations.
class AffineDomains {
    using Int=llvm::APInt;
    using Form=std::vector<Int>; // intercept followed by parameter coefficients
    using Forms=std::vector<Form>;
    static constexpr unsigned width=512;
    const Function& fn;
    const VerifiedModule& module;
    std::map<Reg,Forms> values;
    std::vector<std::vector<Int>> points;
    Forms mixed;
    std::set<std::size_t> coupled;
    unsigned work_limit=8192;
    unsigned work=0;

    void tick() {
        if (++work>work_limit) unknown(fn.span,"affine analysis budget exceeded");
    }
    Form constant(const Int& value) const {
        Form form(fn.parameters.size()+1,Int(width,0));
        form[0]=value;
        return form;
    }
    Form literal(const Value& value) const {
        if (value.bits.getBitWidth()>=width) unknown(fn.span,"affine literal too wide");
        return constant(value.type.is_signed()?value.bits.sext(width):value.bits.zext(width));
    }
    void insert(Forms& forms,const Form& value) {
        tick();
        if (std::find(forms.begin(),forms.end(),value)==forms.end()) {
            if (forms.size()>=128) unknown(fn.span,"too many affine alternatives");
            forms.push_back(value);
        }
    }
    static bool varies(const Form& form) {
        return std::any_of(form.begin()+1,form.end(),[](const Int& x){return !x.isZero();});
    }
    Form combine(Op op,const Form& a,const Form& b,const Span& at) {
        tick();
        const bool left=varies(a);
        if (op==Op::Mul && left && varies(b)) unknown(at,"nonlinear product");
        Form out=a;
        for (std::size_t i=0;i<out.size();++i) {
            bool overflow=false;
            if (op==Op::Add) out[i]=a[i].sadd_ov(b[i],overflow);
            else if (op==Op::Mul) out[i]=(left?a[i]:b[i]).smul_ov(left?b[0]:a[0],overflow);
            else out[i]=a[i].ssub_ov(b[i],overflow);
            if (overflow) unknown(at,"affine coefficient budget exceeded");
        }
        return out;
    }
    void cut(const Form& difference) {
        std::size_t index=0;
        for (std::size_t i=1;i<difference.size();++i) if (!difference[i].isZero()) {
            if (index) {
                for (std::size_t j=1;j<difference.size();++j)
                    if (!difference[j].isZero()) coupled.insert(j-1);
                insert(mixed,difference);
                return;
            }
            index=i;
        }
        if (!index) return;
        // Truncation toward zero is within one of the rational root.
        // Include both neighbors to cover either sign, integral equality
        // and both open rays. Widen before negating the signed minimum.
        auto root=(-difference[0].sext(width+2)).sdiv(difference[index].sext(width+2));
        auto& domain=points[index-1];
        domain.push_back(root-1);
        domain.push_back(root);
        domain.push_back(root+1);
    }
    static std::pair<Int,Int> bounds(const Type& type) {
        if (type.is_signed()) return {Int::getSignedMinValue(type.bits).sext(width),
                                    Int::getSignedMaxValue(type.bits).sext(width)};
        return {Int(width,0),Int::getMaxValue(type.bits).zext(width)};
    }
    const Forms& read(Reg id,const Span& at) const {
        auto it=values.find(id);
        if (it==values.end() || it->second.empty()) unknown(at,"unresolved integer input");
        return it->second;
    }
    using Cursors=std::map<Reg,Value>;
    Value range_argument(Reg id,const Type& type,const Cursors& cursors,const Span& at) {
        if (auto it=cursors.find(id);it!=cursors.end()) return it->second;
        const auto& forms=read(id,at);
        if (forms.size()!=1 || varies(forms.front())) unknown(at,"range bounds and step must be constant");
        const auto& n=forms.front()[0];
        if (type.is_big_integer()) return Value::big_integer(n);
        if (!type.is_fixed_integer() || type.bits>=width ||
            !(type.is_signed()?n.isSignedIntN(type.bits):n.isIntN(type.bits)))
            unknown(at,"range argument outside its integer type");
        return Value::integer(type,n.trunc(type.bits));
    }
    bool advance(const Function& callee,const Instruction& inst,Cursors& cursors) {
        tick();
        std::vector<Value> args;
        for (std::size_t i=0;i<inst.operands.size();++i)
            args.push_back(range_argument(inst.operands[i],callee.parameters[i].type,cursors,inst.span));
        ExecutionLimits limits;
        limits.steps=256;
        try {
            cursors.emplace(inst.result.id,interpret(module,callee.name,args,limits));
        } catch (const Diagnostic& d) {
            // A closed call always traps for these arguments. Replay decides
            // whether a permitted input actually reaches the assertion.
            if (d.code=="E_ASSERT") return false;
            unknown(inst.span,d.code+" while evaluating range");
        }
        return true;
    }
    void visit(const Instruction& inst,std::map<Reg,bool>& known,Cursors& cursors) {
        const auto& type=inst.result.type;
        const auto& at=inst.span;
        if (inst.op==Op::Project || inst.op==Op::VariantProject || inst.op==Op::IsVariant) {
            auto it=cursors.find(inst.operands[0]);
            if (it==cursors.end()) unknown(at,"unresolved range cursor");
            const auto& source=it->second;
            if (inst.op==Op::IsVariant) {
                known.emplace(inst.result.id,source.bits.getZExtValue()==*inst.index);
                return;
            }
            if (inst.op==Op::VariantProject && source.bits.getZExtValue()!=*inst.variant)
                unknown(at,"unavailable range payload");
            const auto& field=source.elements.at(*inst.index);
            if (type.is_integer()) insert(values[inst.result.id],literal(field));
            else cursors.emplace(inst.result.id,field);
            return;
        }
        if (inst.op==Op::Call) {
            tick();
            const auto& callee=module.function(inst.callee);
            // Register numbers are local to a function. Substitute the
            // actual forms at each call site, keeping the caller intact.
            decltype(values) locals;
            for (std::size_t i=0;i<callee.parameters.size();++i) {
                const auto& p=callee.parameters[i];
                if (p.type.is_integer())
                    for (const auto& form:read(inst.operands.at(i),at)) insert(locals[p.id],form);
            }
            values.swap(locals);
            auto result=analyze(callee);
            values.swap(locals);
            if (type.is_integer()) {
                if (result.empty()) unknown(at,"missing scalar return");
                values.emplace(inst.result.id,std::move(result));
            }
            return;
        }
        if (inst.op==Op::Constant) {
            if (type.is_integer()) insert(values[inst.result.id],literal(*inst.literal));
            if (type.kind==TypeKind::Bool) known.emplace(inst.result.id,!inst.literal->bits.isZero());
            return;
        }
        if (inst.op==Op::Not) {
            if (auto it=known.find(inst.operands[0]);it!=known.end()) known.emplace(inst.result.id,!it->second);
            return;
        }
        const bool compare=is_ordering(inst.op) || inst.op==Op::Equal || inst.op==Op::NotEqual;
        if (compare && !values.contains(inst.operands[0])) return; // Bool or Unit
        if (!compare && !type.is_integer()) return;
        if (!compare && inst.op!=Op::Add && inst.op!=Op::Sub && inst.op!=Op::Mul && inst.op!=Op::Neg)
            unknown(at,"operation is not affine");
        if (!compare && type.is_fixed_integer() && (type.bits>=width || type.overflow!=OverflowPolicy::Checked))
            unknown(at,"affine arithmetic requires checked integers below 512 bits");
        const auto& input=read(inst.operands[0],at);
        const bool negate=inst.op==Op::Neg;
        Forms fixed;
        if (negate) fixed.push_back(constant(Int(width,0)));
        else if (inst.literal) fixed.push_back(literal(*inst.literal));
        const auto& other=fixed.empty()?read(inst.operands[1],at):fixed;
        unsigned outcomes=0;
        for (const auto& a:input) for (const auto& b:other) {
            auto form=negate?combine(Op::Sub,b,a,at):combine(compare?Op::Sub:inst.op,a,b,at);
            if (compare) {
                cut(form);
                if (varies(form)) outcomes=3;
                else outcomes|=comparison(inst.op,form[0],Int(width,0))?2:1;
                continue;
            }
            if (type.is_fixed_integer()) {
                auto [low,high]=bounds(type);
                cut(combine(Op::Sub,form,constant(low),at));
                cut(combine(Op::Sub,form,constant(high),at));
            }
            insert(values[inst.result.id],form);
        }
        if (outcomes==1 || outcomes==2) known.emplace(inst.result.id,outcomes==2);
    }
    unsigned visits=0;
    Forms analyze(const Function& f) {
        Forms returns;
        std::vector<unsigned> incoming(f.blocks.size());
        for (const auto& block:f.blocks) for (const auto& edge:block.exit.edges) ++incoming[edge.target];
        std::vector<BlockId> ready;
        for (BlockId i=0;i<f.blocks.size();++i) if (!incoming[i]) ready.push_back(i);
        for (std::size_t i=0;i<ready.size();++i) {
            const auto& block=f.blocks[ready[i]];
            for (const auto& edge:block.exit.edges)
                if (!--incoming[edge.target]) ready.push_back(edge.target);
        }
        struct Flow {
            bool trapped=false;
            std::optional<bool> branch;
        };
        auto transfer=[&](const auto& block,Cursors& cursors) -> Flow {
            std::map<Reg,bool> known;
            for (const auto& inst:block.instructions) {
                if (++visits>100000) unknown(inst.span,"affine call expansion budget exceeded");
                if (inst.op==Op::Call && range_operation(module.function(inst.callee))) {
                    if (!advance(module.function(inst.callee),inst,cursors)) return {true,{}};
                } else visit(inst,known,cursors);
            }
            if (&f!=&fn && block.exit.kind==ExitKind::Return && f.result.is_integer())
                for (const auto& form:read(*block.exit.value,block.exit.span)) insert(returns,form);
            if (block.exit.kind==ExitKind::Branch && known.contains(*block.exit.value))
                return {false,known.at(*block.exit.value)};
            return {};
        };
        bool has_cursor=false;
        for (const auto& block:f.blocks) for (const auto& inst:block.instructions)
            if (!scalar(inst.result.type)) has_cursor=true;
        if (has_cursor || ready.size()!=f.blocks.size()) {
            // Keep each loop header's arguments together. Joining successive
            // counter values would lose the exact exit test. Boolean inputs
            // remain unconstrained, so both successors may be necessary.
            struct State {
                BlockId block;
                decltype(values) integers;
                Cursors cursors;
                bool operator==(const State&) const = default;
            };
            const auto inputs=std::move(values);
            std::vector<State> states{{0,{},{}}};
            for (std::size_t i=0;i<states.size();++i) {
                const auto& block=f.blocks[states[i].block];
                values=inputs;
                values.insert(states[i].integers.begin(),states[i].integers.end());
                auto cursors=states[i].cursors;
                auto [trapped,branch]=transfer(block,cursors);
                if (trapped) continue;
                for (std::size_t k=0;k<block.exit.edges.size();++k) {
                    if (branch && *branch!=(k==0)) continue;
                    const auto& edge=block.exit.edges[k];
                    const auto& params=f.blocks[edge.target].parameters;
                    State next{edge.target,{},{}};
                    for (std::size_t j=0;j<params.size();++j) {
                        if (params[j].type.is_integer()) {
                            for (const auto& form:read(edge.arguments[j],block.exit.span))
                                insert(next.integers[params[j].id],form);
                        } else if (!scalar(params[j].type)) {
                            auto it=cursors.find(edge.arguments[j]);
                            if (it==cursors.end()) unknown(block.exit.span,"missing range state");
                            tick();
                            next.cursors.emplace(params[j].id,it->second);
                        }
                    }
                    if (std::find(states.begin(),states.end(),next)!=states.end()) continue;
                    if (states.size()>=512) unknown(block.exit.span,"affine loop state budget exceeded");
                    states.push_back(std::move(next));
                }
            }
            // Closure covers the cuts. Concrete replay still checks termination.
            return returns;
        }
        for (auto id:ready) {
            const auto& block=f.blocks[id];
            Cursors cursors;
            transfer(block,cursors);
            for (const auto& edge:block.exit.edges) {
                const auto& params=f.blocks[edge.target].parameters;
                for (std::size_t j=0;j<params.size();++j) if (params[j].type.is_integer()) {
                    for (const auto& form:read(edge.arguments[j],block.exit.span)) insert(values[params[j].id],form);
                }
            }
        }
        return returns;
    }

public:
    AffineDomains(const Function& f,const VerifiedModule& m,const Specializations& fixed):fn(f),module(m),points(f.parameters.size()) {
        std::size_t combinations=1;
        for (const auto& domain:fixed) if (!domain.empty()) combinations*=domain.size();
        // Keep the union of all cuts, but start each substitution with
        // fresh registers. Work and instruction limits span the whole proof.
        for (std::size_t index=0;index<combinations;++index) {
            auto row=index;
            values.clear();
            for (std::size_t i=0;i<f.parameters.size();++i) {
                const auto& p=f.parameters[i];
                if (!p.type.is_integer()) continue;
                if (p.type.bits>=width) unknown(f.span,"affine input width exceeds 511 bits");
                auto form=constant(Int(width,0));
                if (fixed[i].empty()) form[i+1]=Int(width,1);
                else {
                    form=literal(fixed[i][row%fixed[i].size()]);
                    row/=fixed[i].size();
                }
                insert(values[p.id],form);
            }
            analyze(f);
        }
    }

    struct JointDomain {
        std::vector<std::size_t> axes;
        std::vector<std::vector<Value>> cases;
    };

private:
    static bool within(const Int& n,const Type& type) {
        if (type.is_big_integer()) return true;
        return type.is_signed()?n.isSignedIntN(type.bits):n.isIntN(type.bits);
    }
    static Value value(const Int& n,const Type& type) {
        return type.is_big_integer()?Value::big_integer(n):Value::integer(type,n.trunc(type.bits));
    }
    Int narrow(const Int& n) const {
        if (!n.isSignedIntN(width)) unknown(fn.span,"affine projection coefficient too wide");
        return n.sextOrTrunc(width);
    }
    // For fixed remaining inputs, an integer threshold and its two
    // neighbors represent equality and both sides of every boundary.
    // Substitute each candidate separately. Comparisons with all threshold
    // floors preserve the sign of each original test, including type bounds.
    using Choices=std::vector<std::pair<std::size_t,Form>>;
    struct RowLess {
        bool operator()(const Form& a,const Form& b) const {
            return std::lexicographical_compare(a.begin(),a.end(),b.begin(),b.end(),
                [](const Int& x,const Int& y){return x.slt(y);});
        }
    };
    std::set<Form,RowLess> seen;
    void project(std::vector<std::size_t> remaining,const Forms& tests,Choices& choices,JointDomain& out) {
        tick();
        if (remaining.empty()) {
            Form args(fn.parameters.size(),Int(width,0));
            for (auto it=choices.rbegin();it!=choices.rend();++it) {
                const auto& [axis,form]=*it;
                // At most 16 products of two signed 512-bit values.
                constexpr unsigned wide=2*width+8;
                auto result=form[0].sext(wide);
                for (auto j:out.axes) if (!form[j+1].isZero())
                    result+=form[j+1].sext(wide)*args[j].sext(wide);
                if (!within(result,fn.parameters[axis].type)) return;
                args[axis]=narrow(result);
            }
            if (!seen.insert(args).second) return;
            if (out.cases.size()>=max_cases) unknown(fn.span,"proof exceeds 65536 cases");
            auto& row=out.cases.emplace_back();
            for (auto axis:out.axes) row.push_back(value(args[axis],fn.parameters[axis].type));
            return;
        }
        // Choose a cheap axis whose thresholds have integral slopes.
        // Fractional intercepts are permitted, with true floor division.
        auto selected=remaining.end();
        std::size_t best=SIZE_MAX;
        for (auto it=remaining.begin();it!=remaining.end();++it) {
            std::size_t cost=points[*it].size();
            for (const auto& test:tests) {
                const auto& d=test[*it+1];
                if (d.isZero()) continue;
                ++cost;
                for (auto j:remaining) if (j!=*it &&
                    !test[j+1].sext(width+2).srem(d.sext(width+2)).isZero()) {
                    cost=SIZE_MAX;
                    break;
                }
                if (cost==SIZE_MAX) break;
            }
            if (cost<best) {selected=it;best=cost;}
        }
        if (selected==remaining.end()) unknown(fn.span,"no integral affine projection axis");
        auto axis=*selected;
        remaining.erase(selected);
        Forms thresholds,independent;
        for (const auto& point:points[axis]) insert(thresholds,constant(narrow(point)));
        for (const auto& test:tests) {
            if (test[axis+1].isZero()) {insert(independent,test);continue;}
            const auto d=test[axis+1].sext(width+2);
            Form line=constant(Int(width,0));
            for (std::size_t i=0;i<test.size();++i) if (i!=axis+1 && !test[i].isZero()) {
                auto n=-test[i].sext(width+2);
                auto q=n.sdiv(d);
                if (!i && n.isNegative()!=d.isNegative() && !n.srem(d).isZero()) --q;
                line[i]=narrow(q);
            }
            insert(thresholds,line);
        }
        Forms candidates;
        const auto one=constant(Int(width,1));
        for (const auto& boundary:thresholds) {
            insert(candidates,boundary);
            insert(candidates,combine(Op::Sub,boundary,one,fn.span));
            insert(candidates,combine(Op::Add,boundary,one,fn.span));
        }
        for (const auto& candidate:candidates) {
            if (!varies(candidate) && !within(candidate[0],fn.parameters[axis].type)) continue;
            auto next=independent;
            for (const auto& boundary:thresholds) {
                auto diff=combine(Op::Sub,candidate,boundary,fn.span);
                if (varies(diff)) insert(next,diff);
            }
            choices.emplace_back(axis,candidate);
            project(remaining,next,choices,out);
            choices.pop_back();
        }
    }

public:
    std::optional<JointDomain> joint() {
        if (mixed.empty()) return {};
        if (coupled.size()>2) {
            // Moving thresholds are projected alongside the original
            // unary cuts, zero and the fixed-width type endpoints.
            JointDomain out{{coupled.begin(),coupled.end()},{}};
            for (auto axis:out.axes) partition(axis);
            Choices choices;
            work_limit=200000;
            work=0;
            project(out.axes,mixed,choices,out);
            seen.clear();
            if (out.cases.empty()) unknown(fn.span,"empty affine projection");
            return out;
        }
        auto x=*coupled.begin(),y=*coupled.rbegin();
        // For each residue x = period*q+r the floor of every y threshold
        // is an integer line in q. Try both orientations for a small period.
        // Inputs have <=512 bits. Scaling by <=32, taking differences and
        // evaluating a line at a crossing needs under 3*512+32 signed bits.
        constexpr unsigned wide=4*width;
        unsigned period=1;
        for (;period<=32;++period) {
            auto fits=[&](std::size_t a,std::size_t b) {
                for (const auto& form:mixed)
                    if (!(form[a+1].sext(wide)*period).srem(form[b+1].sext(wide)).isZero()) return false;
                return true;
            };
            if (fits(x,y)) break;
            if (fits(y,x)) {std::swap(x,y);break;}
        }
        if (period>32) unknown(fn.span,"affine projection period exceeds 32");
        JointDomain out{{x,y},{}};
        const auto& tx=fn.parameters[x].type;
        const auto& ty=fn.parameters[y].type;
        auto unique=[](auto& numbers) {
            std::sort(numbers.begin(),numbers.end(),[](const Int& a,const Int& b){return a.slt(b);});
            numbers.erase(std::unique(numbers.begin(),numbers.end()),numbers.end());
        };
        // Include unary cuts and both ends of each finite domain.
        const auto& fixed_x=partition(x);
        const auto& fixed_y=partition(y);
        std::size_t budget=200000;
        auto charge=[&] {
            if (!budget) unknown(fn.span,"affine projection budget exceeded");
            --budget;
        };
        for (unsigned r=0;r<period;++r) {
            using Line=std::pair<Int,Int>;
            std::vector<Line> lines;
            const Int zero(wide,0);
            for (const auto& v:fixed_y) lines.emplace_back(zero,v.sext(wide));
            for (const auto& form:mixed) {
                auto a=-form[x+1].sext(wide), b=form[y+1].sext(wide);
                auto slope=(a*period).sdiv(b);
                auto num=a*r-form[0].sext(wide);
                auto base=num.sdiv(b);
                if (num.isNegative()!=b.isNegative() && !num.srem(b).isZero()) --base;
                // The exact threshold and its two sides are represented,
                // including a singleton equality or a gap of one integer.
                for (const auto& v:{base-1,base,base+1}) {
                    Line line{slope,v};
                    if (std::find(lines.begin(),lines.end(),line)==lines.end()) lines.push_back(line);
                }
            }
            // Deduplicate immediately. Many comparisons can share the
            // same crossing, especially at zero and at machine bounds.
            auto less=[](const Int& a,const Int& b){return a.slt(b);};
            std::set<Int,decltype(less)> qs(less);
            auto near=[&](const Int& q) {
                qs.insert(q-1);qs.insert(q);qs.insert(q+1);
                if (qs.size()>max_cases) unknown(fn.span,"affine projection budget exceeded");
            };
            for (const auto& v:fixed_x) near((v.sext(wide)-r).sdiv(Int(wide,period)));
            // Between crossings the order of every candidate, threshold
            // floor and bound is fixed. Hence every candidate has the same
            // comparison outcomes and admissibility throughout that cell.
            for (std::size_t i=0;i<lines.size();++i) for (std::size_t j=0;j<i;++j) {
                charge();
                const auto& [m,b]=lines[i];
                const auto& [n,c]=lines[j];
                if (m!=n) near((c-b).sdiv(m-n));
            }
            for (const auto& q:qs) {
                auto xv=q*period+r;
                if (!within(xv,tx)) continue;
                std::vector<Int> ys;
                for (const auto& [m,b]:lines) {
                    charge();
                    auto v=m*q+b;
                    if (within(v,ty)) ys.push_back(std::move(v));
                }
                unique(ys);
                for (const auto& yv:ys) {
                    if (out.cases.size()>=max_cases) unknown(fn.span,"proof exceeds 65536 cases");
                    out.cases.push_back({value(xv,tx),value(yv,ty)});
                }
            }
        }
        if (out.cases.empty()) unknown(fn.span,"empty affine projection");
        return out;
    }

    const std::vector<Int>& partition(std::size_t i) {
        auto& xs=points[i];
        const auto& type=fn.parameters[i].type;
        xs.emplace_back(width+2,0);
        if (type.is_fixed_integer()) {
            auto [lo,hi]=bounds(type);
            lo=lo.sext(width+2);hi=hi.sext(width+2);
            xs.push_back(lo);xs.push_back(hi);
            std::erase_if(xs,[&](const Int& x){return x.slt(lo) || x.sgt(hi);});
        }
        std::sort(xs.begin(),xs.end(),[](const Int& a,const Int& b){return a.slt(b);});
        xs.erase(std::unique(xs.begin(),xs.end()),xs.end());
        return xs;
    }
    std::vector<Value> domain(std::size_t i) {
        const auto& type=fn.parameters[i].type;
        std::vector<Value> result;
        for (const auto& x:partition(i))
            result.push_back(type.is_big_integer()?Value::big_integer(x):Value::integer(type,x.trunc(type.bits)));
        return result;
    }
};

// Coverage and counterexample search share the same executable semantics.
// Only the entry's own failed require may discard a case.
bool replay(const VerifiedModule& module,const Function& f,const std::vector<Value>& args,
            const ExecutionLimits& limits) {
    ExecutionMetrics metrics;
    try {
        interpret(module,f.name,args,limits,&metrics);
        return true;
    } catch (const Diagnostic& d) {
        if (d.code=="E_PRECONDITION" && metrics.entry_precondition_failed) return false;
        if (d.code!="E_PRECONDITION" && d.code!="E_POSTCONDITION" && d.code!="E_ASSERT" && d.code!="E_OVERFLOW" &&
            d.code!="E_DIVIDE_ZERO" && d.code!="E_SHIFT" && d.code!="E_INDEX" && d.code!="E_SLICE")
            unknown(d.span,d.code+" during verification");
        std::string input;
        for (const auto& arg:args) {
            if (!input.empty()) input+=", ";
            input+=arg.str();
        }
        throw Diagnostic("E_COUNTEREXAMPLE","counterexample ("+input+"): "+d.code+" "+d.what(),d.span,d.related);
    }
}

// These are probes, never a covering domain. Keep small witnesses first,
// then machine limits and the neighborhoods of literals in reachable code.
std::vector<Value> probes(const Type& type,const std::vector<const Function*>& reachable) {
    if (type.kind==TypeKind::Bool) return {Value::boolean(false),Value::boolean(true)};
    if (type.kind==TypeKind::Unit) return {Value::unit()};
    if (type.is_text()) {
        std::vector<Value> samples;
        for (auto text:{"","A","é","€","😀","aé€😀"}) samples.push_back(Value::blob(type,text));
        return samples;
    }
    if (type.kind==TypeKind::Bytes) {
        std::vector<Value> samples;
        std::set<std::size_t> lengths;
        auto add=[&](std::size_t n) {
            if (n>max_probe_extent || samples.size()>=31 || !lengths.insert(n).second) return;
            std::string bytes(n,'\0');
            samples.push_back(Value::blob(type,bytes));
            if (!n) return;
            for (std::size_t i=0;i<n;++i) bytes[i]=static_cast<char>(255-i);
            samples.push_back(Value::blob(type,std::move(bytes)));
        };
        // A uniform buffer rarely enters a branch guarded by a marker.
        // Keep probes bounded and replay every proposed counterexample.
        std::vector<std::string> prefixes,suffixes,delimiters,markers;
        auto offer=[&](const std::string& bytes) {
            if (bytes.size()>max_probe_extent || samples.size()>=31) return;
            auto sample=Value::blob(type,bytes);
            if (std::find(samples.begin(),samples.end(),sample)==samples.end())
                samples.push_back(std::move(sample));
        };
        bool reads_length=false,appends=false;
        for (auto n:{0,1,2,3,4}) add(n);
        for (const auto* target:reachable) {
            if (target->result.is_array()) add(target->result.extent);
            for (const auto& block:target->blocks) for (const auto& inst:block.instructions) {
                if (inst.op==Op::DecodeUtf8 || inst.op==Op::DecodeRange) {
                    offer("A\x80");
                    offer("é\xf0\x9f");
                    offer("😀");
                }
                appends|=inst.op==Op::ListAppend || inst.op==Op::ListAppendCow;
                // Probe both sides of the sign transition in whole words.
                if ((inst.op==Op::ReadBE || inst.op==Op::ReadLE) && integer_option(inst.result.type)) {
                    const auto& word=inst.result.type.type_arguments.front();
                    auto n=word.bits/8;
                    if (word.is_signed() && word.bits%8==0 && n && n<=max_probe_extent) {
                        std::string bytes(n,'\0');
                        for (auto sign:{127,128}) {
                            bytes[inst.op==Op::ReadBE?0:n-1]=static_cast<char>(sign);
                            offer(bytes);
                        }
                    }
                }
                reads_length|=inst.op==Op::ConvertExact || inst.op==Op::ReadBE || inst.op==Op::ReadLE;
                if ((inst.op==Op::ContainsText || inst.op==Op::FindBytes || inst.op==Op::RFindBytes) &&
                    inst.literal && inst.literal->type.kind==TypeKind::Bytes &&
                    inst.literal->data.size()<=max_probe_extent && samples.size()<31) {
                    const auto& marker=inst.literal->data.bytes();
                    if ((inst.op==Op::FindBytes || inst.op==Op::RFindBytes) && !marker.empty()) {
                        if (inst.operands.size()==3 && delimiters.size()<4) delimiters.push_back(marker);
                        if (markers.size()<4 && std::find(markers.begin(),markers.end(),marker)==markers.end())
                            markers.push_back(marker);
                    }
                    offer(marker);
                    if (marker.size()>1) {
                        offer(marker.substr(0,marker.size()/2));
                        offer(marker.substr(marker.size()/2));
                    }
                    if (!marker.empty()) {
                        // Containment need not be a prefix or a suffix.
                        offer(std::string(1,marker.front()?'\0':'x')+marker);
                        offer(marker+std::string(1,marker.back()?'\0':'x'));
                    }
                }
                if ((inst.op==Op::StartsWith || inst.op==Op::EndsWith) && inst.literal &&
                    inst.literal->type.kind==TypeKind::Bytes && inst.literal->data.size()<=max_probe_extent) {
                    auto& patterns=inst.op==Op::StartsWith?prefixes:suffixes;
                    if (patterns.size()<4) {
                        patterns.push_back(inst.literal->data.bytes());
                        offer(patterns.back());
                    }
                }
                if (inst.result.type.is_array()) add(inst.result.type.extent);
                if (inst.literal && inst.literal->type.is_integer())
                    add(inst.literal->bits.getLimitedValue(max_probe_extent+1));
            }
        }
        if (appends && reads_length) {
            // A count of two needs more than two payload bytes for a
            // word list. Distinguish offsets, byte order and padding bits.
            for (unsigned n=1;n<=4;++n) for (unsigned pos=0;pos<n;++pos) {
                std::string header(n,'\0');
                header[pos]=2;
                offer(header+"\x81\x02\x03\x04\x05\x06\x07\x08");
            }
        }
        // A byte used as a length often rules out both zero-filled
        // and descending probes. Try distinct payload bytes and a
        // one-byte truncation for short prefixes in either byte order.
        if (reads_length) {
            auto frame=[&](std::size_t n,unsigned pos) {
                std::string header(n,'\0');
                header[pos]=2;
                offer(header+"ab");
                offer(header+"a");
            };
            // A length field can be followed by other header fields.
            // Try header sizes observed in the code, before bare prefixes.
            for (auto it=lengths.rbegin();it!=lengths.rend() && *it>4 && samples.size()<31;++it)
                if (*it<=max_probe_extent-2)
                    for (unsigned pos=0;pos<4;++pos) frame(*it,pos);
            for (unsigned n=1;n<=4;++n) {
                frame(n,0);
                if (n>1) frame(n,n-1);
            }
        }
        // Exercise both searches on one input, e.g. a field separator
        // followed by the line delimiter that closes its search window.
        for (const auto& inner:delimiters) for (const auto& outer:markers)
            if (inner!=outer && samples.size()<31) offer(inner+outer);
        prefixes.emplace_back();
        suffixes.emplace_back();
        for (const auto& head:prefixes) for (const auto& tail:suffixes) {
            if (head.empty() && tail.empty()) continue;
            auto overlap=marker_overlap(head,tail);
            if (overlap) offer(head+tail.substr(overlap));
            offer(head+tail);
            offer(head+std::string(1,'\xff')+tail);
        }
        // A uniform record can make all field offsets look identical.
        // Put a single delimiter in one field, preserving the input size.
        for (auto it=lengths.rbegin();it!=lengths.rend() && samples.size()<31;++it)
            for (const auto& marker:delimiters) {
                if (*it<=marker.size()) continue;
                auto fill=std::string(*it-marker.size(),marker.front()?'\0':'x');
                offer(marker+fill);
                offer(fill+marker);
            }
        return samples;
    }
    if (proof_list(type)) {
        auto element=type.sequence_element();
        if (element.bits>4096) return {};
        auto width=element.is_big_integer()?64u:element.bits;
        std::vector<Value> samples;
        for (unsigned n:{0,1,2,3,4,7,8,15,16,255,256}) {
            if (n>max_probe_extent) continue;
            // Distinguish equal-length inputs, including singletons.
            for (unsigned base=0;base<=(n!=0);++base) {
                std::vector<Value> items;
                items.reserve(n);
                for (unsigned i=0;i<n;++i) {
                    if (element.is_product()) {
                        std::vector<Value> fields;
                        for (const auto& field:element.elements)
                            fields.push_back(Value::integer(field,llvm::APInt(field.bits,i+base+fields.size())));
                        items.push_back(Value::product(element,std::move(fields)));
                        continue;
                    }
                    llvm::APInt bits(width,i+base);
                    items.push_back(element.is_big_integer()?Value::big_integer(bits):Value::integer(element,bits));
                }
                samples.push_back(Value::list(type,std::move(items)));
            }
        }
        return samples;
    }
    if (type.is_array()) {
        auto element=type.sequence_element();
        if (type.extent>max_probe_extent || !element.is_integer() || element.bits>4096) return {};
        std::vector<Value> samples;
        auto fill=[&](const llvm::APInt& bits) {
            auto v=element.is_big_integer()?Value::big_integer(bits):Value::integer(element,bits);
            auto array=Value::array(type,std::vector<Value>(type.extent,v));
            if (std::find(samples.begin(),samples.end(),array)==samples.end()) samples.push_back(std::move(array));
        };
        auto width=element.is_big_integer()?64u:element.bits;
        fill(llvm::APInt(width,0));
        fill(llvm::APInt(64,type.extent).zextOrTrunc(width));
        if (element.is_signed()) fill(llvm::APInt::getAllOnes(width));
        if (element.is_fixed_integer())
            fill(element.is_signed()?llvm::APInt::getSignedMaxValue(width):llvm::APInt::getMaxValue(width));
        // Uniform arrays cannot expose a read from the wrong position.
        if (type.extent>1) {
            std::vector<Value> ramp;
            for (unsigned i=0;i<type.extent;++i) {
                llvm::APInt bits(width,i);
                ramp.push_back(element.is_big_integer()?Value::big_integer(bits):Value::integer(element,bits));
            }
            samples.push_back(Value::array(type,std::move(ramp)));
        }
        return samples;
    }
    if (type.bits>4096) return {};
    using Int=llvm::APInt;
    std::vector<Value> out;
    auto add=[&](const Int& x) {
        if (out.size()>=32) return;
        if (type.is_fixed_integer() && !(type.is_signed()?x.isSignedIntN(type.bits):
                                         !x.isNegative() && x.isIntN(type.bits))) return;
        auto v=type.is_big_integer()?Value::big_integer(x):Value::integer(type,x.sextOrTrunc(type.bits));
        if (std::find(out.begin(),out.end(),v)==out.end()) out.push_back(std::move(v));
    };
    for (int n:{0,1,-1,2,-2,3,-3,4}) add(Int(32,n,true));
    if (type.is_fixed_integer()) {
        auto top=Int::getOneBitSet(type.bits+2,type.bits-type.is_signed());
        add(top-1);
        add(top-2);
        if (type.is_signed()) {add(-top);add(-top+1);}
    }
    for (const auto* target:reachable) for (const auto& p:target->parameters) if (p.type.is_array()) {
        Int n(64,p.type.extent);
        add(n);add(n-1);add(n+1);
    }
    bool try_distinct=type.is_fixed_integer() && type.bits>16;
    for (const auto* target:reachable) for (const auto& block:target->blocks) for (const auto& inst:block.instructions) {
        // Small integers or all-ones limits cannot expose every
        // permutation. Leave the top byte zero for signed/narrow fields.
        if (try_distinct && (inst.op==Op::WriteBE || inst.op==Op::WriteLE)) {
            Int pattern(type.bits,0);
            for (unsigned i=0;i<(type.bits-1)/8;++i)
                pattern.insertBits((i+1)&255,8*i,8);
            add(pattern);
            try_distinct=false;
        }
        if (out.size()>=32) return out;
        if (!inst.literal || inst.literal->type!=type) continue;
        const auto& bits=inst.literal->bits;
        if (bits.getBitWidth()>4096) continue;
        auto width=bits.getBitWidth()+3;
        auto x=type.is_signed()?bits.sext(width):bits.zext(width);
        for (int sign:{1,-1}) {
            if (sign<0 && !type.is_signed()) break;
            auto n=sign>0?x:-x;
            add(n);add(n+1);add(n-1);
        }
    }
    return out;
}

void seek_counterexample(const VerifiedModule& module,const Function& f,
                         const std::vector<const Function*>& reachable,const std::vector<Value>& hint) {
    ExecutionLimits limits;
    limits.trace_calls=true;
    // A single axis has at most 32 probes. Allow room for both the
    // loop and a range postcondition within the overall replay budget.
    limits.steps=f.parameters.size()==1?8192:4096;
    limits.bigint_bits=std::min(limits.bigint_bits,4096u);
    using Row=std::vector<std::size_t>;
    std::set<Row> seen;
    constexpr unsigned replay_budget=192;
    unsigned incomplete=0,attempts=0;
    auto probe=[&](const std::vector<Value>& args) {
        if (attempts>=replay_budget || incomplete>=8) return false;
        ++attempts;
        try {
            replay(module,f,args,limits);
        } catch (const Diagnostic& d) {
            if (d.code!="E_PROOF_UNKNOWN") throw;
            ++incomplete;
        }
        return true;
    };
    // Spend one of the existing attempts on the full, correlated
    // input before filtering the independently sampled axes.
    if (!hint.empty()) probe(hint);
    InputIntervals prefix(f);
    std::vector<std::vector<Value>> samples;
    std::size_t longest=1;
    for (const auto& p:f.parameters) {
        auto& domain=samples.emplace_back(probes(p.type,reachable));
        // Avoid spending the pair budget on known precondition failures.
        std::erase_if(domain,[&](const Value& v){return prefix.excludes(p.id,v);});
        if (domain.empty()) return;
        longest=std::max(longest,domain.size());
    }
    auto attempt=[&](const Row& row) {
        if (!seen.insert(row).second) return true;
        std::vector<Value> args;
        for (std::size_t j=0;j<row.size();++j) args.push_back(samples[j][row[j]]);
        return probe(args);
    };
    // Two individually clear fragments can form a delimiter together.
    // Spend at most 16 of the existing replay attempts on marker pairs.
    std::vector<std::size_t> buffers;
    for (std::size_t j=0;j<samples.size();++j)
        if (f.parameters[j].type.kind==TypeKind::Bytes) buffers.push_back(j);
    if (buffers.size()>=2) {
        std::set<std::string_view> markers;
        std::vector<Value> args;
        for (const auto& domain:samples) args.push_back(domain.front());
        // A diagonal pass can miss two different required markers.
        // Try both orders since operands may be local block parameters.
        std::vector<const Value*> edges;
        for (const auto& block:f.blocks) for (const auto& inst:block.instructions) {
            if (edges.size()==3 || (inst.op!=Op::StartsWith && inst.op!=Op::EndsWith) ||
                !inst.literal || inst.literal->data.size()>max_probe_extent) continue;
            if (std::none_of(edges.begin(),edges.end(),[&](const auto* v){return v->data==inst.literal->data;}))
                edges.push_back(&*inst.literal);
        }
        for (auto* a:edges) for (auto* b:edges) if (a!=b) {
            args[buffers[0]]=*a;
            args[buffers[1]]=*b;
            if (!probe(args)) return;
        }
        for (const auto* target:reachable) for (const auto& block:target->blocks) for (const auto& inst:block.instructions) {
            if (attempts>=16 || !inst.literal ||
                (inst.op!=Op::ContainsText && inst.op!=Op::FindBytes && inst.op!=Op::RFindBytes) ||
                inst.literal->data.size()>max_probe_extent) continue;
            const auto& bytes=inst.literal->data.bytes();
            if (!markers.insert(bytes).second) continue;
            for (std::size_t k=1;k<bytes.size() && attempts<16;++k) {
                args[buffers[0]]=Value::blob(Type::bytes(),bytes.substr(0,k));
                args[buffers[1]]=Value::blob(Type::bytes(),bytes.substr(k));
                if (!probe(args)) return;
            }
        }
    }
    // A hit ending exactly at the exclusive stop needs both a marker
    // and its length. Independent probes rarely choose them together.
    if (!buffers.empty()) {
        auto limit=attempts+8;
        std::vector<Value> args;
        for (const auto& domain:samples) args.push_back(domain.front());
        for (const auto& block:f.blocks) for (const auto& inst:block.instructions) {
            if (attempts>=limit || (inst.op!=Op::FindBytes && inst.op!=Op::RFindBytes) ||
                !inst.literal || inst.literal->type.kind!=TypeKind::Bytes ||
                inst.literal->data.size()>max_probe_extent ||
                inst.operands.size()<(inst.op==Op::FindBytes?3u:2u)) continue;
            for (auto buffer:buffers) {
                args[buffer]=*inst.literal;
                for (std::size_t j=0;j<args.size() && attempts<limit;++j) {
                    const auto& type=f.parameters[j].type;
                    if (type!=Type::natural(64)) continue;
                    args[j]=Value::integer(type,llvm::APInt(64,inst.literal->data.size()));
                    if (!probe(args)) return;
                    args[j]=samples[j].front();
                }
                args[buffer]=samples[buffer].front();
            }
        }
    }
    // Vary one argument against the first two surviving defaults. Also
    // vary all axes together, then cover pairs while budget remains.
    for (std::size_t k=0;k<longest;++k) {
        Row diagonal(samples.size());
        for (std::size_t j=0;j<samples.size();++j)
            if (k<samples[j].size()) diagonal[j]=k;
        for (std::size_t base:{0,1}) {
            Row row(samples.size());
            for (std::size_t j=0;j<samples.size();++j) row[j]=base%samples[j].size();
            for (std::size_t j=0;j<samples.size();++j) if (k<samples[j].size()) {
                auto saved=row[j];
                row[j]=k;
                if (!attempt(row)) return;
                row[j]=saved;
            }
        }
        if (!attempt(diagonal)) return;
    }
    // Some products fail only when several arguments reach different
    // extrema together. Replay corners of the surviving integer probes
    // within the existing budget. These need not be the true endpoints.
    if (samples.size()>=3 && samples.size()<=4 &&
        std::all_of(f.parameters.begin(),f.parameters.end(),[](const auto& p){return p.type.is_fixed_integer();})) {
        Row low,high;
        for (const auto& domain:samples) {
            auto [lo,hi]=std::minmax_element(domain.begin(),domain.end(),[](const Value& a,const Value& b) {
                return a.type.is_signed()?a.bits.slt(b.bits):a.bits.ult(b.bits);
            });
            low.push_back(lo-domain.begin());
            high.push_back(hi-domain.begin());
        }
        for (unsigned mask=0;mask<(1u<<samples.size());++mask) {
            Row row=low;
            for (std::size_t j=0;j<row.size();++j)
                if (mask&(1u<<j)) row[j]=high[j];
            if (!attempt(row)) return;
        }
    }
    // Exercise nonuniform contents together with distinct positions.
    // The pair sweep alone can miss a swap with a third untouched index.
    auto sequence=[](const auto& p){return p.type.is_array() || p.type.is_list() || p.type.kind==TypeKind::Bytes;};
    if (std::any_of(f.parameters.begin(),f.parameters.end(),sequence)) {
        // Try varying each length or position against small equal
        // offsets, e.g. a two-element copy observed at position one.
        for (std::size_t axis=0;axis<samples.size();++axis) {
            if (!f.parameters[axis].type.is_integer()) continue;
            Row row(samples.size());
            for (std::size_t j=0;j<samples.size();++j)
                row[j]=sequence(f.parameters[j])?samples[j].size()-1:1%samples[j].size();
            for (std::size_t k=0;k<4 && k<samples[axis].size();++k) {
                row[axis]=k;
                if (!attempt(row)) return;
            }
        }
        for (unsigned offset=0;offset<4;++offset) {
            Row row(samples.size());
            unsigned next=offset;
            for (std::size_t j=0;j<samples.size();++j)
                row[j]=sequence(f.parameters[j])?samples[j].size()-1:next++%samples[j].size();
            if (!attempt(row)) return;
        }
        // A two-element overlap needs distinct offsets, a length of
        // two, and an observation at the first or last copied position.
        for (unsigned base:{0,1}) for (unsigned order:{0,1}) {
            Row row(samples.size());
            unsigned axis=0;
            for (std::size_t j=0;j<samples.size();++j) {
                const auto& domain=samples[j];
                if (sequence(f.parameters[j])) row[j]=domain.size()-1;
                if (!f.parameters[j].type.is_integer()) continue;
                unsigned wanted=axis<2?(axis^order):axis==2?2:base;
                ++axis;
                auto it=std::find_if(domain.begin(),domain.end(),[&](const Value& v){return v.bits==wanted;});
                if (it!=domain.end()) row[j]=it-domain.begin();
            }
            if (axis>=3 && !attempt(row)) return;
        }
    }
    // A one-element interval at a machine boundary needs two adjacent
    // endpoints and a nonzero length. Probe it before the pair sweep.
    for (std::size_t a=0;a<samples.size();++a) {
        const auto& type=f.parameters[a].type;
        if (!type.is_fixed_integer()) continue;
        for (std::size_t i=0;i<samples[a].size();++i) {
            const auto& x=samples[a][i].bits;
            bool high=type.is_signed()?x.isMaxSignedValue():x.isMaxValue();
            bool low=type.is_signed()?x.isMinSignedValue():x.isMinValue();
            if (!high && !low) continue;
            auto neighbor=high?x-1:x+1;
            for (std::size_t b=0;b<samples.size();++b) {
                if (b==a || f.parameters[b].type!=type) continue;
                auto it=std::find_if(samples[b].begin(),samples[b].end(),
                    [&](const Value& v){return v.bits==neighbor;});
                if (it==samples[b].end()) continue;
                Row row(samples.size());
                for (std::size_t j=0;j<samples.size();++j) row[j]=1%samples[j].size();
                row[a]=i;
                row[b]=it-samples[b].begin();
                if (!attempt(row)) return;
            }
        }
    }
    // A nonempty span may require several capacities to move together.
    // Probe small equal lengths against zero offsets, keeping the same
    // global replay budget. Five arguments give at most 64 such rows.
    if (samples.size()>=3 && samples.size()<=5) {
        for (std::size_t k:{1,2}) for (unsigned mask=1;mask<(1u<<samples.size());++mask) {
            Row row(samples.size());
            for (std::size_t j=0;j<samples.size();++j)
                if ((mask&(1u<<j)) && k<samples[j].size()) row[j]=k;
            if (!attempt(row)) return;
        }
    }
    for (std::size_t a=0;a<samples.size();++a) for (std::size_t b=a+1;b<samples.size();++b) {
        Row row(samples.size());
        for (row[a]=1;row[a]<samples[a].size();++row[a])
            for (row[b]=1;row[b]<samples[b].size();++row[b])
                if (!attempt(row)) return;
    }
    // Finish small integer probe grids. A failure at a mixed interior
    // point may evade every pair, corner and diagonal. These are still
    // probes only, never a proof that all inputs were covered.
    if (samples.size()<3) return;
    std::size_t total=1;
    for (std::size_t j=0;j<samples.size();++j) {
        if (!f.parameters[j].type.is_fixed_integer() || samples[j].size()>replay_budget/total) return;
        total*=samples[j].size();
    }
    Row row(samples.size());
    for (std::size_t i=0;i<total;++i) {
        if (!attempt(row)) return;
        for (std::size_t j=0;j<row.size();++j) {
            if (++row[j]<samples[j].size()) break;
            row[j]=0;
        }
    }
}

// The finite domain depends only on the entry arguments. A function
// constructing records, variants or byte sequences can still have a
// small input space. Never count an opaque argument as zero bits.
bool small_domain(const Function& f) {
    std::size_t cases=1;
    for (const auto& p:f.parameters) {
        const auto& type=p.type;
        if (type.kind==TypeKind::Unit) continue;
        if (!type.is_fixed_integer() && type.kind!=TypeKind::Bool) return false;
        if (type.bits>=std::numeric_limits<std::size_t>::digits) return false;
        auto cardinality=std::size_t{1}<<type.bits;
        if (cardinality>max_cases/cases) return false;
        cases*=cardinality;
    }
    return true;
}

enum class Coverage { Order, Arithmetic, Exhaustive };
std::string prove_by_replay(const VerifiedModule& module,const Function& f,
                            const std::vector<const Function*>& reachable,Coverage coverage,
                            std::vector<Value>* hint=nullptr) {
    const bool arithmetic=coverage!=Coverage::Order;
    std::optional<AffineDomains> affine;
    Specializations fixed(f.parameters.size());
    bool specialized=false;
    if (coverage==Coverage::Arithmetic && !small_domain(f)) {
        try {
            affine.emplace(f,module,fixed);
        } catch (const Diagnostic& d) {
            if (d.code!="E_PROOF_UNKNOWN") throw;
            InputIntervals prefix(f);
            std::size_t remaining=max_cases;
            bool symbolic=false;
            for (std::size_t i=0;i<f.parameters.size();++i) {
                if (!f.parameters[i].type.is_integer()) continue;
                fixed[i]=prefix.domain(f.parameters[i],remaining);
                if (fixed[i].empty()) symbolic=true;
                else {
                    remaining/=fixed[i].size();
                    specialized=true;
                }
            }
            // A bounded argument need not be the loop bound. If
            // specialization leaves a symbolic loop, try induction on
            // the original inputs and all their entry constraints.
            try {
                if (!specialized) throw;
                if (symbolic) affine.emplace(f,module,fixed);
            } catch (const Diagnostic& failure) {
                if (failure.code=="E_PROOF_UNKNOWN" && prove_induction(module,f,false,nullptr,hint))
                    return "PROVED: scalar MIR contracts (polynomial loop induction)";
                throw;
            }
        }
    }
    std::vector<std::vector<Value>> domains;
    auto joint=affine?affine->joint():std::nullopt;
    std::vector<std::size_t> column(f.parameters.size(),SIZE_MAX);
    if (joint) for (std::size_t j=0;j<joint->axes.size();++j) column[joint->axes[j]]=j;
    std::size_t count=joint?joint->cases.size():1;
    for (const auto& p:f.parameters) {
        const auto& type=p.type;
        auto& domain=domains.emplace_back();
        if (column[domains.size()-1]!=SIZE_MAX) continue;
        if (!fixed[domains.size()-1].empty()) domain=std::move(fixed[domains.size()-1]);
        else if (type.kind==TypeKind::Bool) domain={Value::boolean(false),Value::boolean(true)};
        else if (type.kind==TypeKind::Unit) domain={Value::unit()};
        else if (!arithmetic) domain=representatives(f,type,reachable);
        else if (affine) domain=affine->domain(domains.size()-1);
        else {
            for (unsigned i=0;i<(1u<<type.bits);++i)
                domain.push_back(Value::integer(type,llvm::APInt(type.bits,i)));
        }
        if (domain.empty() || domain.size()>max_cases/count) unknown(f.span,"proof exceeds 65536 cases");
        count*=domain.size();
    }
    ExecutionLimits limits;
    limits.trace_calls=true;
    limits.steps=std::min<std::size_t>(100000,10000000/count);
    std::size_t valid=0;
    for (std::size_t i=0;i<count;++i) {
        auto index=joint?i/joint->cases.size():i;
        std::vector<Value> args;
        for (const auto& domain:domains) {
            if (column[args.size()]!=SIZE_MAX) {
                args.push_back(joint->cases[i%joint->cases.size()][column[args.size()]]);
                continue;
            }
            args.push_back(domain[index%domain.size()]);
            index/=domain.size();
        }
        if (replay(module,f,args,limits)) ++valid;
    }
    if (!valid) unknown(f.span,"requires excludes every input");
    const char* method=arithmetic?"exhaustive":"order representatives";
    if (affine) method="affine partitions";
    if (joint) method=joint->axes.size()==2?"paired affine partitions":"joint affine partitions";
    std::ostringstream report;
    report<<"PROVED: "<<(coverage==Coverage::Exhaustive?"":"scalar ")<<"MIR contracts ("
          <<(specialized?"bounded inputs, ":"")<<method
          <<", "<<valid<<" admitted of "<<count<<")";
    return report.str();
}

}

// Recognize the verified loop behind std.iter.all and std.iter.any.
// Follow the cursor through block arguments to check both its initial
// value and the backedge. Reject any additional work in the helper.
static bool matches_range_loop(const VerifiedModule& module,const Function& f,bool any) {
    if (f.parameters.size()!=2 ||
        f.parameters[0].type.nominal!="Range" || f.result.kind!=TypeKind::Bool) return false;
    auto target=[&](const Edge& e)->const Block& {return f.blocks[e.target];};
    auto source=[&](const Edge& e,Reg id) {
        const auto& params=target(e).parameters;
        for (std::size_t i=0;i<params.size();++i)
            if (params[i].id==id) return e.arguments[i];
        return id; // Function parameters are visible in every block.
    };
    auto returns=[&](const Edge& e,bool expected) {
        const auto& b=target(e);
        if (b.exit.kind!=ExitKind::Return || b.instructions.size()!=1) return false;
        const auto& c=b.instructions.front();
        return c.op==Op::Constant && b.exit.value==c.result.id &&
               c.literal && c.literal->bits.isZero()!=expected;
    };
    const auto& entry=f.blocks.front();
    if (!entry.instructions.empty() || entry.exit.kind!=ExitKind::Jump) return false;
    const auto& start=entry.exit.edges.front();
    const auto& head=target(start);
    if (head.instructions.size()!=2 || head.exit.kind!=ExitKind::Branch ||
        !returns(head.exit.edges[1],!any)) return false;
    const auto& next=head.instructions[0];
    const auto& present=head.instructions[1];
    if (next.op!=Op::Call || next.operands.size()!=1 || !range_operation(module.function(next.callee)) ||
        source(start,next.operands[0])!=f.parameters[0].id ||
        present.op!=Op::IsVariant || present.index!=1 || present.operands[0]!=next.result.id ||
        head.exit.value!=present.result.id) return false;
    const auto& some=head.exit.edges[0];
    const auto& body=target(some);
    if (body.instructions.size()!=(any?4:5) || body.exit.kind!=ExitKind::Branch ||
        !returns(body.exit.edges[0],any)) return false;
    const auto& pair=body.instructions[0];
    const auto& item=body.instructions[1];
    const auto& successor=body.instructions[2];
    const auto& test=body.instructions[3];
    if (pair.op!=Op::VariantProject || pair.variant!=1 || pair.index!=0 ||
        source(some,pair.operands[0])!=next.result.id ||
        item.op!=Op::Project || item.index!=0 || item.operands[0]!=pair.result.id ||
        successor.op!=Op::Project || successor.index!=1 || successor.operands[0]!=pair.result.id ||
        test.op!=Op::CallIndirect || test.operands.size()!=2 || test.operands[0]!=f.parameters[1].id ||
        test.operands[1]!=item.result.id) return false;
    if (any) {
        if (body.exit.value!=test.result.id) return false;
    } else {
        const auto& neg=body.instructions[4];
        if (neg.op!=Op::Not || neg.operands[0]!=test.result.id || body.exit.value!=neg.result.id) return false;
    }
    std::vector<const Edge*> path{&body.exit.edges[1]};
    while (path.back()->target!=start.target) {
        const auto& block=target(*path.back());
        if (!block.instructions.empty() || block.exit.kind!=ExitKind::Jump || path.size()>f.blocks.size())
            return false;
        path.push_back(&block.exit.edges.front());
    }
    Reg cursor=next.operands[0];
    for (auto it=path.rbegin();it!=path.rend();++it) cursor=source(**it,cursor);
    return cursor==successor.result.id;
}

RangePredicate range_predicate(const VerifiedModule& module,const Function& f) {
    if (f.name.starts_with("std::iter::all::[") && matches_range_loop(module,f,false)) return RangePredicate::All;
    if (f.name.starts_with("std::iter::any::[") && matches_range_loop(module,f,true)) return RangePredicate::Any;
    return RangePredicate::None;
}

static std::string prove_contracts_impl(const VerifiedModule& module,const Function& f,bool replay_errors,
                                        const HeaderCalls* calls=nullptr,ProofAccess* observed=nullptr) {
    bool goal=false,arithmetic=false,arrays=false,access=false,can_replay=true;
    bool lists=false,predicates=false,quantified=false,bytes=false,conversion=false,packed=false,aggregates=false;
    auto supported=[&](const Type& type) {
        if (type.is_blob()) {bytes=true;return true;}
        if (proof_list(type)) {lists=true;return true;}
        if (!type.is_array()) return scalar(type);
        arrays=true;
        can_replay&=type.extent<=max_probe_extent;
        return type.sequence_element().is_integer();
    };
    const auto limit=f.result.kind==TypeKind::Bytes?max_byte_proof_inputs:16u;
    if (f.parameters.size()>limit) unknown(f.span,"expected at most "+std::to_string(limit)+" inputs");
    // Check the whole direct call graph before executing any case. A
    // helper can contribute constants, arithmetic and index obligations.
    // Only the root supplies explicit proof goals.
    std::vector<const Function*> reachable;
    std::set<const Function*> active;
    std::map<const Function*,unsigned> depths;
    auto scan=[&](auto&& self,const Function& target,unsigned depth)->unsigned {
        if (depth>32) unknown(target.span,"proof call depth exceeds 32");
        if (auto found=depths.find(&target);found!=depths.end()) return found->second;
        if (!active.insert(&target).second) unknown(target.span,"recursive proof call");
        if (!supported(target.result) && (&target==&f || !proof_aggregate(target.result)))
            unknown(target.span,"expected a scalar, integer array, list of integers or integer records, Text or Bytes result");
        reachable.push_back(&target);
        unsigned height=1;
        for (const auto& p:target.parameters)
            if (!supported(p.type) && (&target==&f || !proof_aggregate(p.type)))
                unknown(target.span,"expected scalar, integer array, list of integers or integer records, Text or Bytes inputs");
        for (const auto& block:target.blocks) {
            for (const auto& inst:block.instructions) {
                if (inst.op==Op::ClosureCreate || inst.op==Op::FunctionRef) {
                    predicates=true;
                    height=std::max(height,1+self(self,module.function(inst.callee),depth+1));
                    if (height>32) unknown(inst.span,"proof call depth exceeds 32");
                    continue;
                }
                if (!supported(inst.result.type) && !proof_aggregate(inst.result.type) &&
                    inst.op!=Op::ReadBE && inst.op!=Op::ReadLE &&
                    inst.op!=Op::FindBytes && inst.op!=Op::RFindBytes &&
                    inst.op!=Op::Call && inst.op!=Op::VariantProject && inst.op!=Op::Project)
                    unknown(inst.span,"non-scalar operation");
                switch (inst.op) {
                case Op::StartsWith: case Op::EndsWith: case Op::ContainsText:
                case Op::FindBytes: case Op::RFindBytes: break;
                case Op::WriteBE: case Op::WriteLE:
                    bytes=true;break;
                case Op::ReadBE: case Op::ReadLE:
                    if (!integer_option(inst.result.type)) unknown(inst.span,"expected integer byte read");
                    bytes=true;break;
                case Op::TryConvert:
                    if (!integer_conversion_result(inst.result.type)) unknown(inst.span,"expected fixed integer conversion");
                    conversion=true;break;
                case Op::GetIndex:
                    if (!integer_option(inst.result.type)) unknown(inst.span,"expected integer element");
                    arrays=true;break;
                case Op::TextJoin: case Op::JoinList:
                    if (inst.result.type.kind!=TypeKind::Bytes) unknown(inst.span,"expected Bytes join");
                    bytes=true;break;
                case Op::BitNot:
                    arithmetic=true;packed=true;break;
                case Op::ListAppend: case Op::ListAppendCow: case Op::ListLength:
                    lists=true;break;
                case Op::List:
                    if (proof_list(inst.result.type)) break;
                    [[fallthrough]];
                case Op::Product: case Op::Tuple: case Op::MakeVariant:
                    if (!proof_aggregate(inst.result.type)) unknown(inst.span,"unsupported aggregate");
                    aggregates=true;break;
                case Op::ConvertExact:
                    if (!inst.result.type.is_fixed_integer()) unknown(inst.span,"expected fixed integer widening");
                    conversion=true;break;
                case Op::EncodeUtf8: case Op::DecodeUtf8: case Op::DecodeRange: bytes=true;break;
                case Op::BytesToArray: case Op::ArrayToBytes: case Op::ByteLength:
                case Op::ArrayLength: case Op::Array: case Op::ArrayFill:
                    arrays=true;break;
                case Op::Slice:
                    if (inst.result.type.kind!=TypeKind::Bytes && !proof_list(inst.result.type))
                        unknown(inst.span,"expected Bytes or a list of integers or integer records");
                    access=true;break;
                case Op::Index: case Op::CheckIndex: case Op::ReplaceIndex:
                    arrays=true;access=true;break;
                case Op::IsVariant: case Op::VariantProject: case Op::Project:
                    arithmetic=true;break;
                case Op::Call:
                    if (range_operation(module.function(inst.callee))) {arithmetic=true;break;}
                    if (range_predicate(module,module.function(inst.callee))!=RangePredicate::None) {quantified=true;break;}
                    height=std::max(height,1+self(self,module.function(inst.callee),depth+1));
                    if (height>32) unknown(inst.span,"proof call depth exceeds 32");
                    break;
                case Op::Assert: case Op::Ensure:
                    if (&target==&f) goal=true;
                    break;
                case Op::Require: case Op::Constant: case Op::Not:
                case Op::Equal: case Op::NotEqual: case Op::Less: case Op::Greater:
                case Op::LessEqual: case Op::GreaterEqual: break;
                case Op::Neg:
                    if (!inst.result.type.is_big_integer()) arithmetic=true;
                    break;
                case Op::Add: case Op::Sub: case Op::Mul:
                case Op::FloorDiv: case Op::Mod:
                    arithmetic=true;break;
                case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr:
                    packed=true;arithmetic=true;break;
                default: unknown(inst.span,"operation outside the scalar proof fragment");
                }
            }
        }
        active.erase(&target);
        depths.emplace(&target,height);
        return height;
    };
    scan(scan,f,1);
    if (predicates && !quantified) unknown(f.span,"unsupported callable outside range predicate");
    if (!goal && !access) unknown(f.span,"no ensures or assert to prove");
    std::vector<Value> hint;
    const bool symbolic=lists || arrays || bytes || quantified || conversion || aggregates;
    try {
        if (symbolic) {
            if (prove_induction(module,f,true,calls,nullptr,observed)) {
                if (observed) observed->symbolic=true;
                if (lists) return goal?"PROVED: list bounds and MIR contracts":"PROVED: list bounds";
                if (bytes) return goal?"PROVED: sequence bounds and MIR contracts":"PROVED: sequence bounds";
                if (aggregates && !arrays && !quantified) return "PROVED: MIR contracts on constructed values";
                if (conversion && !arrays && !quantified) return "PROVED: integer MIR contracts";
                if (!arrays) return "PROVED: MIR contracts over ranges";
                return goal?"PROVED: array bounds and MIR contracts":"PROVED: array bounds";
            }
            if (lists) unknown(f.span,"could not establish list bounds and contracts");
            if (bytes) unknown(f.span,"could not establish sequence bounds and contracts");
            if (aggregates && !arrays && !quantified) unknown(f.span,"could not establish contracts on constructed values");
            if (conversion && !arrays && !quantified) unknown(f.span,"could not establish integer contracts");
            unknown(f.span,arrays?"could not establish array bounds and contracts":"could not establish range contracts");
        }
        // Elision is restricted to the symbolic range path. In particular,
        // never fall through to interpreter enumeration during a build.
        if (!replay_errors) unknown(f.span,"no verified range predicate");
        if (packed && prove_induction(module,f,true)) return "PROVED: integer MIR contracts";
        return prove_by_replay(module,f,reachable,arithmetic?Coverage::Arithmetic:Coverage::Order,&hint);
    } catch (const Diagnostic& d) {
        if (replay_errors && can_replay && d.code=="E_PROOF_UNKNOWN") {
            // Only exhaustive replay of the complete
            // domain can turn an inconclusive symbolic result into a proof.
            // Neither replay path is available to --elide-proven.
            seek_counterexample(module,f,reachable,hint);
            if (symbolic && small_domain(f))
                return prove_by_replay(module,f,reachable,Coverage::Exhaustive);
        }
        throw;
    }
}

void prove_header_calls(const VerifiedModule& module,const Function& root,const HeaderCalls& calls,
                        ProofAccess* observed) {
    if (!root.name.starts_with("<prove:") || root.result.kind!=TypeKind::Bytes || !calls.child)
        unknown(root.span,"expected a private header obligation");
    // A concrete replay cannot establish a contract with abstract child results.
    prove_contracts_impl(module,root,false,&calls,observed);
}

std::string prove_contracts(const VerifiedModule& module,const Function& f,ProofAccess* observed) {
    return prove_contracts_impl(module,f,true,nullptr,observed);
}

namespace {
// Match direct range predicates with at most one intervening negation.
std::optional<std::size_t> range_check(const VerifiedModule& module,const Block& block,std::size_t i) {
    const auto& code=block.instructions;
    if (!i || code[i].op!=Op::Ensure) return {};
    Reg value=code[i].operands.front();
    if (code[i-1].op==Op::Not) {
        const auto& neg=code[--i];
        if (!i || neg.result.id!=value) return {};
        value=neg.operands.front();
    }
    const auto& call=code[i-1];
    if (call.op!=Op::Call || call.result.id!=value ||
        range_predicate(module,module.function(call.callee))==RangePredicate::None) return {};
    return i-1;
}

// MIR operands are local to the block except for function parameters.
// Remove producers only when their last use disappears.
std::size_t trim_ranges(const VerifiedModule& module,Block& block) {
    if (block.exit.kind!=ExitKind::Return) return 0;
    auto& code=block.instructions;
    std::map<Reg,std::size_t> uses;
    for (const auto& inst:code) for (auto v:inst.operands) ++uses[v];
    if (block.exit.value) ++uses[*block.exit.value];
    std::set<Reg> dead,candidates;
    auto remove=[&](const Instruction& inst) {
        dead.insert(inst.result.id);
        for (auto v:inst.operands) if (!--uses[v]) candidates.insert(v);
    };
    std::size_t count=0;
    for (std::size_t i=code.size();i>0;) {
        const auto& inst=code[--i];
        if (inst.op==Op::Ensure && i && !uses[inst.result.id]) {
            auto start=range_check(module,block,i);
            if (!start || uses[code[*start].result.id]!=1 || uses[code[i-1].result.id]!=1) continue;
            remove(inst);
            while (i>*start) remove(code[--i]);
            ++count;
        } else if (candidates.contains(inst.result.id)) {
            if (inst.op==Op::Constant || inst.op==Op::ArrayLength || inst.op==Op::ByteLength ||
                inst.op==Op::ClosureCreate || inst.op==Op::FunctionRef ||
                (inst.op==Op::Call && range_operation(module.function(inst.callee))))
                remove(inst);
        }
    }
    if (count) std::erase_if(code,[&](const auto& inst){return dead.contains(inst.result.id);});
    return count;
}
}

std::size_t elide_proven_ranges(VerifiedModule& module) {
    std::optional<Module> rewritten;
    std::size_t total=0;
    const auto& functions=module.get().functions;
    for (std::size_t i=0;i<functions.size();++i) {
        const auto& f=functions[i];
        bool candidate=false;
        for (const auto& block:f.blocks) if (block.exit.kind==ExitKind::Return) {
            const auto& code=block.instructions;
            for (std::size_t j=1;j<code.size();++j)
                if (range_check(module,block,j)) {candidate=true;break;}
            if (candidate) break;
        }
        if (!candidate) continue;
        try {
            // Never execute probes as part of compilation. Any unsupported
            // obligation leaves all runtime checks in this function intact.
            prove_contracts_impl(module,f,false);
        } catch (const Diagnostic& d) {
            if (d.code=="E_PROOF_UNKNOWN" || d.code=="E_COUNTEREXAMPLE") continue;
            throw;
        }
        if (!rewritten) rewritten=module.get();
        for (auto& block:rewritten->functions[i].blocks) total+=trim_ranges(module,block);
    }
    if (total) module=VerifiedModule::verify(std::move(*rewritten));
    return total;
}
}
