#include "prove.hpp"
#include "lang/interpreter.hpp"
#include <algorithm>
#include <map>
#include <optional>
#include <sstream>

namespace lang {
namespace {
constexpr std::size_t max_cases=65536;

[[noreturn]] void unknown(const Span& site,const std::string& reason) {
    throw Diagnostic("E_PROOF_UNKNOWN","not proved: "+reason,site);
}

bool scalar(const Type& type) {
    return type.is_integer() || type.kind==TypeKind::Bool || type.kind==TypeKind::Unit;
}

// With only order tests, every execution is invariant under a strictly
// increasing renaming fixing the literals. At most n distinct argument
// values occur in each open interval. Keep n representatives or the whole
// interval if shorter. Work in a wider signed domain even for UInt.
std::vector<Value> representatives(const Function& f,const Type& type) {
    unsigned n=0,width=32;
    for (const auto& p:f.parameters) if (p.type==type) ++n;
    if (type.bits>4096) unknown(f.span,"integer input width exceeds 4096 bits");
    if (type.is_fixed_integer()) width=std::max(width,type.bits+2);
    std::vector<llvm::APInt> points;
    bool symmetric=false;
    for (const auto& block:f.blocks) for (const auto& inst:block.instructions) {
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

// Abstract values are finite sets of affine forms. Joining by union and
// combining every pair may introduce spurious cuts, never omit a real one.
// Each nonconstant comparison or checked range must reduce to one variable.
class AffineDomains {
    using Int=llvm::APInt;
    using Form=std::vector<Int>; // intercept followed by parameter coefficients
    using Forms=std::vector<Form>;
    static constexpr unsigned width=512;
    const Function& fn;
    std::map<Reg,Forms> values;
    std::vector<std::vector<Int>> points;
    unsigned work=0;

    void tick() {
        if (++work>8192) unknown(fn.span,"affine analysis budget exceeded");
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
    void cut(const Form& difference,const Span& at) {
        std::size_t index=0;
        for (std::size_t i=1;i<difference.size();++i) if (!difference[i].isZero()) {
            if (index) unknown(at,"comparison depends on multiple integer inputs");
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
    void visit(const Instruction& inst) {
        const auto& type=inst.result.type;
        const auto& at=inst.span;
        if (inst.op==Op::Constant) {
            if (type.is_integer()) insert(values[inst.result.id],literal(*inst.literal));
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
        for (const auto& a:input) for (const auto& b:other) {
            auto form=negate?combine(Op::Sub,b,a,at):combine(compare?Op::Sub:inst.op,a,b,at);
            if (compare) {cut(form,at);continue;}
            if (type.is_fixed_integer()) {
                auto [low,high]=bounds(type);
                cut(combine(Op::Sub,form,constant(low),at),at);
                cut(combine(Op::Sub,form,constant(high),at),at);
            }
            insert(values[inst.result.id],form);
        }
    }
public:
    explicit AffineDomains(const Function& f):fn(f),points(f.parameters.size()) {
        for (std::size_t i=0;i<f.parameters.size();++i) {
            const auto& p=f.parameters[i];
            if (!p.type.is_integer()) continue;
            if (p.type.bits>=width) unknown(f.span,"affine input width exceeds 511 bits");
            auto form=constant(Int(width,0));
            form[i+1]=Int(width,1);
            insert(values[p.id],form);
        }
        std::vector<unsigned> incoming(f.blocks.size());
        for (const auto& block:f.blocks) for (const auto& edge:block.exit.edges) ++incoming[edge.target];
        std::vector<BlockId> ready;
        for (BlockId i=0;i<f.blocks.size();++i) if (!incoming[i]) ready.push_back(i);
        for (std::size_t i=0;i<ready.size();++i) {
            const auto& block=f.blocks[ready[i]];
            for (const auto& inst:block.instructions) visit(inst);
            for (const auto& edge:block.exit.edges) {
                const auto& params=f.blocks[edge.target].parameters;
                for (std::size_t j=0;j<params.size();++j) if (params[j].type.is_integer()) {
                    for (const auto& form:read(edge.arguments[j],block.exit.span)) insert(values[params[j].id],form);
                }
                if (!--incoming[edge.target]) ready.push_back(edge.target);
            }
        }
        if (ready.size()!=f.blocks.size()) unknown(f.span,"affine analysis requires an acyclic control flow");
    }

    std::vector<Value> domain(std::size_t i) {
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
        std::vector<Value> result;
        for (const auto& x:xs)
            result.push_back(type.is_big_integer()?Value::big_integer(x):Value::integer(type,x.trunc(type.bits)));
        return result;
    }
};

}

std::string prove_contracts(const VerifiedModule& module,const Function& f) {
    bool goal=false,arithmetic=false;
    if (f.parameters.size()>16 || !scalar(f.result)) unknown(f.span,"expected a scalar function with at most 16 inputs");
    for (const auto& p:f.parameters)
        if (!scalar(p.type)) unknown(f.span,"only integer, Bool and Unit inputs are supported");
    for (const auto& block:f.blocks) {
        for (const auto& inst:block.instructions) {
            if (!scalar(inst.result.type)) unknown(inst.span,"non-scalar operation");
            switch (inst.op) {
            case Op::Assert: case Op::Ensure: goal=true;break;
            case Op::Require: case Op::Constant: case Op::Not:
            case Op::Equal: case Op::NotEqual: case Op::Less: case Op::Greater:
            case Op::LessEqual: case Op::GreaterEqual: break;
            case Op::Neg:
                if (!inst.result.type.is_big_integer()) arithmetic=true;
                break;
            case Op::Add: case Op::Sub: case Op::Mul:
            case Op::FloorDiv: case Op::Mod: case Op::BitNot: case Op::BitAnd:
            case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr:
                arithmetic=true;break;
            default: unknown(inst.span,"operation outside the scalar proof fragment");
            }
        }
    }
    if (!goal) unknown(f.span,"no ensures or assert to prove");
    // Keep exhaustive checking for small finite domains even when the
    // function uses operations outside the affine fragment.
    unsigned bits=0;
    for (const auto& p:f.parameters)
        bits+=p.type.is_big_integer()?17:std::min<unsigned>(17,p.type.bits);
    std::optional<AffineDomains> affine;
    if (arithmetic && bits>16) affine.emplace(f);
    std::vector<std::vector<Value>> domains;
    std::size_t count=1;
    for (const auto& p:f.parameters) {
        const auto& type=p.type;
        auto& domain=domains.emplace_back();
        if (type.kind==TypeKind::Bool) domain={Value::boolean(false),Value::boolean(true)};
        else if (type.kind==TypeKind::Unit) domain={Value::unit()};
        else if (!arithmetic) domain=representatives(f,type);
        else if (affine) domain=affine->domain(domains.size()-1);
        else {
            for (unsigned i=0;i<(1u<<type.bits);++i)
                domain.push_back(Value::integer(type,llvm::APInt(type.bits,i)));
        }
        if (domain.empty() || domain.size()>max_cases/count) unknown(f.span,"proof exceeds 65536 cases");
        count*=domain.size();
    }
    ExecutionLimits limits;
    limits.steps=std::min<std::size_t>(100000,10000000/count);
    std::size_t valid=0;
    for (std::size_t i=0;i<count;++i) {
        auto index=i;
        std::vector<Value> args;
        for (const auto& domain:domains) {
            args.push_back(domain[index%domain.size()]);
            index/=domain.size();
        }
        try {
            interpret(module,f.name,args,limits);
            ++valid;
        } catch (const Diagnostic& d) {
            if (d.code=="E_PRECONDITION") continue;
            if (d.code!="E_POSTCONDITION" && d.code!="E_ASSERT" && d.code!="E_OVERFLOW" &&
                d.code!="E_DIVIDE_ZERO" && d.code!="E_SHIFT")
                unknown(d.span,d.code+" during verification");
            std::string input;
            for (const auto& arg:args) {
                if (!input.empty()) input+=", ";
                input+=arg.str();
            }
            throw Diagnostic("E_COUNTEREXAMPLE","counterexample ("+input+"): "+d.code+" "+d.what(),d.span,d.related);
        }
    }
    if (!valid) unknown(f.span,"requires excludes every input");
    std::ostringstream report;
    report<<"PROVED: scalar MIR contracts ("<<(affine?"affine partitions":arithmetic?"exhaustive":"order representatives")
          <<", "<<valid<<" admitted of "<<count<<")";
    return report.str();
}
}
