#include "lang/numeric.hpp"
#include "lang/interpreter.hpp"
#include "lang/hir.hpp"
#include "lang/session.hpp"
#include "lang/native.hpp"
#include <fstream>
#include <iostream>
#include <functional>
#include <sstream>

using namespace lang;
namespace {
const Type A=Type::big_integer(), B=Type::boolean(), U32=Type::natural(32);
const Span site{"bigint.lsyn",10,18};
std::size_t checks{};
void check(bool ok,std::string_view what) {
    ++checks;
    if (!ok) throw std::runtime_error(std::string(what));
}
void rejects(std::string_view code,const std::function<void()>& fn,std::string_view message={}) {
    ++checks;
    try { fn(); }
    catch (const Diagnostic& d) {
        if (d.code==code && (message.empty() || d.what()==message)) return;
        throw std::runtime_error("unexpected "+d.code+": "+d.what());
    }
    throw std::runtime_error("missing "+std::string(code));
}
Value big(std::int64_t n) {
    return Value::big_integer(llvm::APInt(64,static_cast<std::uint64_t>(n),true));
}
Value u32(unsigned n) { return Value::integer(U32,llvm::APInt(32,n)); }
Value parse(std::string_view s,unsigned limit=default_bigint_bits) { return numeric::parse_integer(s,limit,site); }
Instruction constant(Reg r,Value v) { return {{r,v.type},Op::Constant,{},std::move(v),{},site}; }
Instruction op(Reg r,Type t,Op kind,std::vector<Reg> operands,std::string callee={}) {
    return {{r,t},kind,std::move(operands),{},std::move(callee),site};
}
Terminator ret(Reg r) { return {ExitKind::Return,r,{},site}; }
Terminator jump(BlockId target,std::vector<Reg> args) { return {ExitKind::Jump,{},{{target,std::move(args)}},site}; }
Terminator branch(Reg cond,Edge yes,Edge no) { return {ExitKind::Branch,cond,{std::move(yes),std::move(no)},site}; }
bool comparison(Op code) { return code==Op::Equal || code==Op::NotEqual || code==Op::Less || code==Op::LessEqual || code==Op::Greater || code==Op::GreaterEqual; }
bool unary(Op code) { return code==Op::Neg || code==Op::BitNot || code==Op::ConvertExact; }
Function function(Op code,Type first=A,Type second=A,std::optional<Type> output={}) {
    Type result=output.value_or(comparison(code)?B:first);
    std::vector<Binding> params{{0,first}};
    std::vector<Reg> args{0};
    if (!unary(code)) { params.push_back({1,second}); args.push_back(1); }
    return {"f",std::move(params),result,{{{}, {op(2,result,code,std::move(args))},ret(2)}},site};
}
Value eval(Op code,const std::vector<Value>& args,ExecutionLimits limits={}) {
    return interpret(VerifiedModule::verify({{function(code)}}),"f",args,limits);
}
void representation() {
    check(A.str()=="Int" && A.well_formed() && A.is_integer() && !A.is_fixed_integer(),"arbitrary type");
    for (auto [spelling,expected] : std::vector<std::pair<std::string,std::string>>{
         {"0","0"},{"-0","0"},{"-1","-1"},{"+42","42"},{"0X0000_ff","255"},{"-0b10000000","-128"},
         {"0o777","511"},{"123_456_789","123456789"},
         {"12345678901234567890123456789012345678901234567890","12345678901234567890123456789012345678901234567890"}}) {
        auto v=parse(spelling);
        check(v.well_formed() && v.type==A && v.str()==expected,"parse canonical value");
    }
    check(parse("-1").bits.getBitWidth()==1 && parse("0").bits.getBitWidth()==1,"canonical zero and -1");
    check(parse("1").bits.getBitWidth()==2 && parse("127").bits.getBitWidth()==8 && parse("-128").bits.getBitWidth()==8,"signed width");
    for (auto s : {"","+","-","00","012","0_0","0x","0x_1","0b102","0o8","1__2","1_","_1","12abc","1.0","1e3"," 1","1 ","+-1"})
        rejects("E_LITERAL",[&]{parse(s);});
    rejects("E_LIMIT",[]{parse("128",8);});
    check(parse("-128",8)==big(-128),"negative endpoint fits");
    rejects("E_LIMIT",[]{parse("0",0);});
    rejects("E_LIMIT",[]{parse("1",maximum_bigint_bits+1);});
    rejects("E_LIMIT",[]{parse(std::string(10000,'9'),64);});
    check(parse("0x"+std::string(10000,'0')+"f",5)==big(15),"leading zero digits do not allocate huge magnitude");
    auto invalid=Value{A,llvm::APInt(64,0)};
    check(!invalid.well_formed(),"noncanonical arbitrary width detected");
    Function f{"constant",{},A,{{{}, {constant(0,invalid)},ret(0)}},site};
    rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
    f.blocks[0].instructions[0].literal=parse("128");
    rejects("E_LIMIT",[&]{VerifiedModule::verify({{f}},VerifyLimits{4096,8});});
    auto m=VerifiedModule::verify({{function(Op::Neg)}});
    rejects("E_ARGUMENT",[&]{interpret(m,"f",{invalid});});
    rejects("E_MIR",[&]{
        auto bad=Type{TypeKind::BigInt,0,OverflowPolicy::Wrapping};
        VerifiedModule::verify({{function(Op::Neg,bad)}});
    });
}
void small_oracle() {
    for (int a=-32;a<=32;++a) {
        check(eval(Op::Neg,{big(a)})==big(-a),"neg");
        check(eval(Op::BitNot,{big(a)})==big(~a),"not");
        for (int b=-32;b<=32;++b) {
            check(eval(Op::Add,{big(a),big(b)})==big(a+b),"add");
            check(eval(Op::Sub,{big(a),big(b)})==big(a-b),"sub");
            check(eval(Op::Mul,{big(a),big(b)})==big(a*b),"mul");
            check(eval(Op::BitAnd,{big(a),big(b)})==big(a&b),"and");
            check(eval(Op::BitOr,{big(a),big(b)})==big(a|b),"or");
            check(eval(Op::BitXor,{big(a),big(b)})==big(a^b),"xor");
            check(eval(Op::Equal,{big(a),big(b)})==Value::boolean(a==b),"eq");
            check(eval(Op::NotEqual,{big(a),big(b)})==Value::boolean(a!=b),"ne");
            check(eval(Op::Less,{big(a),big(b)})==Value::boolean(a<b),"lt");
            check(eval(Op::LessEqual,{big(a),big(b)})==Value::boolean(a<=b),"le");
            check(eval(Op::Greater,{big(a),big(b)})==Value::boolean(a>b),"gt");
            check(eval(Op::GreaterEqual,{big(a),big(b)})==Value::boolean(a>=b),"ge");
            if (b) {
                int q=a/b;
                if (a%b && ((a<0)!=(b<0))) --q;
                check(eval(Op::FloorDiv,{big(a),big(b)})==big(q),"floor div");
                check(eval(Op::Mod,{big(a),big(b)})==big(a-q*b),"mod");
            } else {
                rejects("E_DIVIDE_ZERO",[&]{eval(Op::FloorDiv,{big(a),big(b)});});
                rejects("E_DIVIDE_ZERO",[&]{eval(Op::Mod,{big(a),big(b)});});
            }
            if (b<0) {
                rejects("E_SHIFT",[&]{eval(Op::Shl,{big(a),big(b)});});
                rejects("E_SHIFT",[&]{eval(Op::Shr,{big(a),big(b)});});
            } else {
                auto power=std::int64_t(1)<<b;
                check(eval(Op::Shl,{big(a),big(b)})==big(a*power),"left shift");
                auto q=a/power;
                if (a<0 && a%power) --q;
                check(eval(Op::Shr,{big(a),big(b)})==big(q),"arithmetic right shift");
            }
        }
    }
}
void python_oracle() {
    std::map<std::string,Op> codes{{"add",Op::Add},{"sub",Op::Sub},{"mul",Op::Mul},
        {"div",Op::FloorDiv},{"mod",Op::Mod},{"and",Op::BitAnd},{"or",Op::BitOr},{"xor",Op::BitXor},
        {"eq",Op::Equal},{"ne",Op::NotEqual},{"lt",Op::Less},{"le",Op::LessEqual},
        {"gt",Op::Greater},{"ge",Op::GreaterEqual},{"shl",Op::Shl},{"shr",Op::Shr},{"neg",Op::Neg},{"not",Op::BitNot}};
    std::ifstream input(LANG_BIGINT_ORACLE);
    if (!input) throw std::runtime_error("cannot read bigint oracle");
    std::string line;
    unsigned cases=0;
    while (std::getline(input,line)) {
        if (line.empty() || line.starts_with('#')) continue;
        std::istringstream fields(line);
        std::string name,a,b,wanted;
        if (!(fields>>name>>a>>b>>wanted)) throw std::runtime_error("invalid oracle row");
        auto code=codes.at(name);
        std::vector<Value> args{parse(a)};
        if (b!="-") args.push_back(parse(b));
        auto actual=eval(code,args);
        check(actual.well_formed() && actual.str()==wanted,"Python arbitrary Int oracle "+name);
        ++cases;
    }
    check(cases==480,"oracle completeness");
}
void limits() {
    auto restricted=ExecutionLimits::application();
    restricted.bigint_live_bytes=24;
    rejects("E_LIMIT",[&]{eval(Op::Shl,{big(1),big(maximum_bigint_bits-2)},restricted);},
        "arbitrary Int live payload budget exhausted");
    rejects("E_LIMIT",[&]{eval(Op::Shl,{big(1),big(maximum_bigint_bits-1)},restricted);},
        "arbitrary Int exceeds bit budget");
    ExecutionLimits bits{1000,32,8,1024};
    rejects("E_LIMIT",[&]{eval(Op::Add,{big(127),big(1)},bits);},"arbitrary Int exceeds bit budget");
    check(eval(Op::Add,{big(127),big(-127)},bits)==big(0),"carry temporary can shrink");
    check(eval(Op::Mul,{big(-128),big(1)},bits)==big(-128),"boundary product");
    check(eval(Op::Mul,{big(-128),big(0)},bits)==big(0),"zero product");
    rejects("E_LIMIT",[&]{eval(Op::Mul,{big(-128),big(-1)},bits);});
    rejects("E_LIMIT",[&]{eval(Op::FloorDiv,{big(-128),big(-1)},bits);});
    check(eval(Op::Mod,{big(-128),big(-1)},bits)==big(0),"mathematical mod exact");
    check(eval(Op::Shl,{big(-1),big(7)},bits)==big(-128),"negative shift endpoint");
    rejects("E_LIMIT",[&]{eval(Op::Shl,{big(1),big(7)},bits);});
    auto huge=parse("12345678901234567890123456789012345678901234567890");
    check(eval(Op::Shr,{big(-5),huge})==big(-1),"unbounded count saturates right shift");
    check(eval(Op::Shl,{big(0),huge})==big(0),"zero huge left shift");
    rejects("E_LIMIT",[&]{eval(Op::Shl,{big(1),huge});});
    rejects("E_SHIFT",[&]{eval(Op::Shl,{big(0),big(-1)});});
    // Small payload budget rejects otherwise valid arithmetic.
    auto small=ExecutionLimits{1000,32,65536,16};
    rejects("E_LIMIT",[&]{eval(Op::Add,{big(1),big(1)},small);},"arbitrary Int live payload budget exhausted");
}
Function loop_function() {
    return {"loop",{{0,U32}},A,{
        {{},{constant(1,u32(0)),constant(2,big(0)),constant(3,u32(1))},jump(1,{0,2,1,3})},
        {{{4,U32},{5,A},{6,U32},{7,U32}},{op(8,B,Op::Equal,{4,6})},branch(8,{2,{5}},{3,{4,5,6,7}})},
        {{{9,A}},{},ret(9)},
        {{{10,U32},{11,A},{12,U32},{13,U32}},
         {constant(14,big(1)),op(15,A,Op::Add,{11,14}),op(16,U32,Op::Sub,{10,13})},jump(1,{16,15,12,13})}
    },site};
}
void lifetimes() {
    auto m=VerifiedModule::verify({{loop_function()}});
    ExecutionMetrics a,b;
    check(interpret(m,"loop",{u32(100)}, {},&a)==big(100),"loop result");
    check(interpret(m,"loop",{u32(10000)}, {},&b)==big(10000),"large loop result");
    check(a.peak_bigint_bytes==b.peak_bigint_bytes && b.peak_bigint_bytes==24,"loop payload reclaimed every edge");
    auto limits=ExecutionLimits{1000000,1024,65536,b.peak_bigint_bytes};
    check(interpret(m,"loop",{u32(10000)},limits)==big(10000),"exact live budget succeeds");
    --limits.bigint_live_bytes;
    rejects("E_LIMIT",[&]{interpret(m,"loop",{u32(100)},limits);});
    Function callee{"callee",{{0,A}},A,{{{},{},ret(0)}},site};
    Function caller{"caller",{{0,A}},A,{{{}, {op(1,A,Op::Call,{0},"callee")},ret(1)}},site};
    auto calls=VerifiedModule::verify({{caller,callee}});
    check(interpret(calls,"caller",{big(77)},ExecutionLimits{1000,16,65536,16})==big(77),"callee payload released on return");
    rejects("E_LIMIT",[&]{interpret(calls,"caller",{big(77)},ExecutionLimits{1000,16,65536,8});});
}
void arithmetic_literals() {
    for (auto [kind,expected]:{std::pair{Op::Add,0}, {Op::Sub,258}, {Op::Mul,-16641},
                              {Op::FloorDiv,-1}, {Op::Mod,0}}) {
        auto inst=op(1,A,kind,{0});
        inst.literal=big(-129);
        Function f{"calc",{{0,A}},A,{{{},{inst},ret(1)}},site};
        auto m=VerifiedModule::verify({{f}});
        check(interpret(m,"calc",{big(129)})==big(expected),"signed literal arithmetic");
        VerifyLimits limits;
        limits.bigint_bits=8;
        rejects("E_LIMIT",[&]{VerifiedModule::verify({{f}},limits);});
        auto& bad=f.blocks[0].instructions[0];
        bad.operands={0,0};
        rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
        bad.operands={0};
        bad.literal=u32(1);
        rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
        f.parameters[0].type=f.result=bad.result.type=U32;
        rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
    }
}
void literal_indexes() {
    const auto byte=Type::natural(8);
    auto read=op(1,byte,Op::Index,{0});
    read.literal=big(0);
    Function f{"read",{{0,Type::bytes()}},byte,{{{},{read},ret(1)}},site};
    auto m=VerifiedModule::verify({{f}});
    ExecutionLimits cap;
    cap.bigint_live_bytes=0;
    auto input=Value::blob(Type::bytes(),"A");
    check(interpret(m,"read",{input},cap).bits==65,"constant byte index needs no live Int");
    auto& inst=f.blocks[0].instructions[0];
    inst.literal=big(128);
    VerifyLimits limits;
    limits.bigint_bits=8;
    rejects("E_LIMIT",[&]{VerifiedModule::verify({{f}},limits);});
    cap.bigint_bits=8;
    auto large=VerifiedModule::verify({{f}});
    rejects("E_LIMIT",[&]{interpret(large,"read",{input},cap);});
    cap.bigint_bits=9;
    rejects("E_INDEX",[&]{interpret(large,"read",{input},cap);});
    inst.operands={0,0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
    inst.operands={0};
    inst.literal=u32(1);
    rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
    inst.literal=big(0);
    f.parameters[0].type=Type::list(byte);
    rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
}
void literal_comparisons() {
    auto compare=op(1,B,Op::Less,{0});
    compare.literal=big(-129);
    Function f{"below",{{0,A}},B,{{{},{compare},ret(1)}},site};
    auto m=VerifiedModule::verify({{f}});
    check(interpret(m,"below",{big(-130)})==Value::boolean(true),"negative comparison literal");
    VerifyLimits limits;
    limits.bigint_bits=8;
    rejects("E_LIMIT",[&]{VerifiedModule::verify({{f}},limits);});
    auto& inst=f.blocks[0].instructions[0];
    inst.operands={0,0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
    inst.operands={0};
    inst.literal=u32(1);
    rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
    f.parameters[0].type=U32;
    rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
}
void conversions() {
    auto fixed=Type::integer(8),uns=Type::natural(8);
    check(numeric::domain_included(fixed,A) && numeric::domain_included(uns,A) && !numeric::domain_included(A,fixed),"domain inclusion");
    check(numeric::convert_exact(Value::integer(uns,llvm::APInt(8,255)),A)==big(255),"unsigned to exact arbitrary");
    check(numeric::convert_exact(Value::integer(fixed,llvm::APInt(8,128)),A)==big(-128),"signed to exact arbitrary");
    check(numeric::convert_exact(big(-128),fixed).str()=="-128","literal narrowing representability");
    rejects("E_CONVERSION",[&]{numeric::convert_exact(big(128),fixed);});
    auto wide=VerifiedModule::verify({{function(Op::ConvertExact,uns,A,A)}});
    check(interpret(wide,"f",{Value::integer(uns,llvm::APInt(8,255))})==big(255),"MIR widening");
    rejects("E_LIMIT",[&]{interpret(wide,"f",{Value::integer(uns,llvm::APInt(8,255))},ExecutionLimits{1000,32,8,128});});
    rejects("E_MIR",[&]{VerifiedModule::verify({{function(Op::ConvertExact,A,A,fixed)}});});
    auto shift=VerifiedModule::verify({{function(Op::Shr,fixed,A)}});
    check(interpret(shift,"f",{Value::integer(fixed,llvm::APInt(8,128)),parse("123456789012345678901234567890")}).str()=="-1","fixed shift arbitrary count");
    using namespace lang::hir;
    Expr lit{ExprKind::Literal,{},{},parse("128"),site};
    Expr neg{ExprKind::Neg,{lit},{},{},site};
    Expr cast{ExprKind::Cast,{neg},{},{},site,fixed};
    Definition f{"f",{},fixed,{{StmtKind::Return,{},{},{cast},{},{},site}},site};
    auto m=hir::compile({f});
    check(interpret(m,"f").str()=="-128","-128 as Int[8] exact, no premature positive narrowing");
    f.body[0].expressions[0].args[0]=lit;
    rejects("E_CONVERSION",[&]{hir::compile({f});});
    auto mixed=Expr{ExprKind::Add,{lit,Expr{ExprKind::Literal,{},{},Value::integer(fixed,llvm::APInt(8,1)),site}},{},{},site};
    f.result=A; f.body[0].expressions[0]=mixed;
    rejects("E_LITERAL",[&]{hir::compile({f});});
    // Native arbitrary Int is an opaque runtime handle, not LLVM i0.
    check(emit_object(wide,"f").entry.bigint_runtime,"arbitrary conversion selects runtime");
    Function scalar{"scalar",{},B,{{{}, {constant(0,Value::boolean(true))},ret(0)}},site};
    auto disconnected=VerifiedModule::verify({{scalar,function(Op::Add)}});
    check(!emit_object(disconnected,"scalar").entry.bigint_runtime,"unused arbitrary function does not force runtime");
}
}
int main() {
    try {
        representation(); small_oracle(); python_oracle(); limits(); lifetimes(); arithmetic_literals(); literal_indexes(); literal_comparisons(); conversions();
        std::cout<<"Arbitrary Int: "<<checks<<" checks, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr<<"FAILED: "<<e.what()<<'\n';
        return 1;
    }
}
