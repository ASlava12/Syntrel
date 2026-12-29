#include "prove.hpp"
#include "lang/interpreter.hpp"
#include <algorithm>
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
    std::vector<std::vector<Value>> domains;
    std::size_t count=1;
    for (const auto& p:f.parameters) {
        const auto& type=p.type;
        auto& domain=domains.emplace_back();
        if (type.kind==TypeKind::Bool) domain={Value::boolean(false),Value::boolean(true)};
        else if (type.kind==TypeKind::Unit) domain={Value::unit()};
        else if (!arithmetic) domain=representatives(f,type);
        else {
            if (type.is_big_integer() || type.bits>16 || (1u<<type.bits)>max_cases/count)
                unknown(f.span,"arithmetic requires a finite input domain of at most 65536 cases");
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
    report<<"PROVED: scalar MIR contracts ("<<(arithmetic?"exhaustive":"order representatives")
          <<", "<<valid<<" admitted of "<<count<<")";
    return report.str();
}
}
