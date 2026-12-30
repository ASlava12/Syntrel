#include "lang/numeric.hpp"
#include "lang/decimal.hpp"
#include "lang/interpreter.hpp"
#include "lang/hir.hpp"

#include <algorithm>
#include <functional>
#include <iostream>

using namespace lang;
namespace {
const Span site{"numeric.lsyn",12,14};
std::size_t checks{};
void check(bool ok,std::string_view message) {
    ++checks;
    if (!ok) throw std::runtime_error(std::string(message));
}
void reject(std::string_view code,const std::function<void()>& fn) {
    ++checks;
    try { fn(); }
    catch (const Diagnostic& e) {
        if (e.code==code && e.span==site) return;
        throw std::runtime_error("unexpected "+e.code+": "+e.what());
    }
    throw std::runtime_error("missing diagnostic "+std::string(code));
}
Value number(Type t,std::int64_t n) {
    return Value::integer(t,llvm::APInt(t.bits,static_cast<std::uint64_t>(n),false,true));
}
bool comparison(Op op) {
    return op==Op::Equal || op==Op::NotEqual || op==Op::Less
        || op==Op::LessEqual || op==Op::Greater || op==Op::GreaterEqual;
}
bool unary(Op op) { return op==Op::Neg || op==Op::BitNot || op==Op::ConvertExact; }
Function operation(Type t,Op op,Type arg2={},std::optional<Type> result_type={}) {
    Type result=result_type.value_or(comparison(op)?Type::boolean():t);
    std::vector<Binding> params{{0,t}};
    std::vector<Reg> args{0};
    if (!unary(op)) {
        params.push_back({1,arg2==Type::unit()?t:arg2});
        args.push_back(1);
    }
    return {"f",std::move(params),result,{{{},{{{2,result},op,std::move(args),{},{},site}},
          {ExitKind::Return,2,{},site}}},site};
}
std::int64_t low(Type t) { return t.is_signed()?-(std::int64_t(1)<<(t.bits-1)):0; }
std::int64_t high(Type t) { return (std::int64_t(1)<<(t.bits-(t.is_signed()?1:0)))-1; }
std::int64_t decode(Type t,unsigned bits) {
    auto n=static_cast<std::int64_t>(bits);
    return t.is_signed() && n>high(t)?n-(std::int64_t(1)<<t.bits):n;
}
struct Expected {
    std::optional<Value> value;
    std::string_view error;
};
Expected math_result(Type t,std::int64_t r) {
    if (r<low(t) || r>high(t)) {
        if (t.overflow==OverflowPolicy::Checked) return {{},"E_OVERFLOW"};
        if (t.overflow==OverflowPolicy::Saturating) r=std::clamp(r,low(t),high(t));
    }
    // number encodes a modulo 2^N bit pattern, independent of APInt ops.
    return {number(t,r),{}};
}
Expected oracle(Type t,Op op,std::int64_t a,std::int64_t b) {
    switch (op) {
    case Op::Add: return math_result(t,a+b);
    case Op::Sub: return math_result(t,a-b);
    case Op::Mul: return math_result(t,a*b);
    case Op::Neg: return math_result(t,-a);
    case Op::BitNot: return {number(t,~a),{}};
    case Op::BitAnd: return {number(t,a&b),{}};
    case Op::BitOr: return {number(t,a|b),{}};
    case Op::BitXor: return {number(t,a^b),{}};
    case Op::FloorDiv: case Op::Mod: {
        if (!b) return {{},"E_DIVIDE_ZERO"};
        auto q=a/b;
        if (a%b && ((a<0)!=(b<0))) --q;
        return op==Op::FloorDiv?math_result(t,q):Expected{number(t,a-q*b),{}};
    }
    case Op::Shl: case Op::Shr:
        if (b<0) return {{},"E_SHIFT"};
        if (op==Op::Shl) return math_result(t,a*(std::int64_t(1)<<b));
        else {
            auto d=std::int64_t(1)<<b;
            auto q=a/d;
            if (a<0 && a%d) --q;
            return {number(t,q),{}};
        }
    case Op::Equal: return {Value::boolean(a==b),{}};
    case Op::NotEqual: return {Value::boolean(a!=b),{}};
    case Op::Less: return {Value::boolean(a<b),{}};
    case Op::LessEqual: return {Value::boolean(a<=b),{}};
    case Op::Greater: return {Value::boolean(a>b),{}};
    case Op::GreaterEqual: return {Value::boolean(a>=b),{}};
    default: throw std::runtime_error("missing oracle");
    }
}
void exhaustive() {
    constexpr Op ops[]={Op::Add,Op::Sub,Op::Mul,Op::Neg,Op::FloorDiv,Op::Mod,
        Op::BitNot,Op::BitAnd,Op::BitOr,Op::BitXor,Op::Shl,Op::Shr,
        Op::Equal,Op::NotEqual,Op::Less,Op::LessEqual,Op::Greater,Op::GreaterEqual};
    for (unsigned width : {1u,2u,3u,4u})
        for (auto policy : {OverflowPolicy::Checked,OverflowPolicy::Wrapping,OverflowPolicy::Saturating})
            for (Type t : {Type::integer(width,policy),Type::natural(width,policy)})
                for (Op op : ops) {
                    auto m=VerifiedModule::verify({{operation(t,op)}});
                    auto count=1u<<width;
                    for (unsigned a=0;a<count;++a) for (unsigned b=0;b<(unary(op)?1:count);++b) {
                        auto expected=oracle(t,op,decode(t,a),decode(t,b));
                        std::vector<Value> args{number(t,a)};
                        if (!unary(op)) args.push_back(number(t,b));
                        auto run=[&]{return interpret(m,"f",args);};
                        if (!expected.value) reject(expected.error,[&]{run();});
                        else {
                            auto actual=run();
                            if (actual!=*expected.value)
                                throw std::runtime_error(t.str()+" op="+std::to_string(static_cast<int>(op))
                                    +" a="+std::to_string(decode(t,a))+" b="+std::to_string(decode(t,b))
                                    +" expected "+expected.value->str()+", got "+actual.str());
                            ++checks;
                        }
                    }
                }
}
void shifts_and_division() {
    auto type=Type::integer(257);
    auto count=Type::natural(4096);
    auto shift=VerifiedModule::verify({{operation(type,Op::Shl,count)}});
    auto huge=Value::integer(count,llvm::APInt::getOneBitSet(count.bits,4000));
    reject("E_OVERFLOW",[&]{interpret(shift,"f",{number(type,1),huge});});
    check(interpret(shift,"f",{number(type,0),huge})==number(type,0),"zero huge left shift");
    auto right=VerifiedModule::verify({{operation(type,Op::Shr,count)}});
    check(interpret(right,"f",{number(type,0),huge})==number(type,0),"zero huge right shift");
    auto minus_one=Value::integer(type,llvm::APInt::getAllOnes(type.bits));
    check(interpret(right,"f",{minus_one,huge})==minus_one,"sign fill huge right shift");
    auto min=Value::integer(type,llvm::APInt::getSignedMinValue(type.bits));
    auto mod=VerifiedModule::verify({{operation(type,Op::Mod)}});
    check(interpret(mod,"f",{min,minus_one})==number(type,0),"min % -1 does not overflow");
    auto div=VerifiedModule::verify({{operation(type,Op::FloorDiv)}});
    reject("E_OVERFLOW",[&]{interpret(div,"f",{min,minus_one});});
}
void conversion() {
    for (unsigned n=1;n<=6;++n) for (unsigned m=1;m<=6;++m)
        for (auto s : {Type::integer(n),Type::natural(n)})
            for (auto t : {Type::integer(m,OverflowPolicy::Wrapping),Type::natural(m,OverflowPolicy::Saturating)}) {
                check(numeric::domain_included(s,t)==(low(s)>=low(t)&&high(s)<=high(t)),"domain proof");
                for (int a=static_cast<int>(low(s));a<=high(s);++a) {
                    auto arg=number(s,a);
                    auto fits=a>=low(t)&&a<=high(t);
                    check(numeric::representable(arg,t)==fits,"value proof");
                    if (fits) check(numeric::convert_exact(arg,t,site)==number(t,a),"exact converted value");
                    else reject("E_CONVERSION",[&]{numeric::convert_exact(arg,t,site);});
                }
            }
    auto source=Type::natural(8);
    auto target=Type::integer(9,OverflowPolicy::Wrapping);
    auto m=VerifiedModule::verify({{operation(source,Op::ConvertExact,{},target)}});
    check(interpret(m,"f",{number(source,255)})==number(target,255),"unsigned widen");
    reject("E_MIR",[&]{VerifiedModule::verify({{operation(target,Op::ConvertExact,{},source)}});});
    reject("E_MIR",[&]{VerifiedModule::verify({{operation(Type::integer(8),Op::Add,Type::integer(8,OverflowPolicy::Wrapping))}});});
    // Build MIR directly, without the source check. A nearby AND on a
    // different register must not justify a narrowing conversion.
    auto masked=[&](Op op,int mask,Reg converted,Type to) {
        auto from=Type::integer(16);
        Function f{"masked",{{0,from}},to,{{{},{
            {{1,from},Op::Constant,{},number(from,mask),{},site},
            {{2,from},op,{0,1},{},{},site},
            {{3,to},Op::ConvertExact,{converted},{},{},site}},
            {ExitKind::Return,3,{},site}}},site};
        return VerifiedModule::verify({{f}});
    };
    auto narrow=masked(Op::BitAnd,255,2,source);
    check(interpret(narrow,"masked",{number(Type::integer(16),-2)})==number(source,254),"masked signed input");
    reject("E_MIR",[&]{masked(Op::BitAnd,256,2,source);});
    reject("E_MIR",[&]{masked(Op::BitAnd,-1,2,Type::integer(8));});
    reject("E_MIR",[&]{masked(Op::BitAnd,128,2,Type::integer(8));});
    reject("E_MIR",[&]{masked(Op::BitOr,255,2,source);});
    reject("E_MIR",[&]{masked(Op::BitAnd,255,0,source);});
    (void)masked(Op::Shr,8,2,Type::integer(8));
    reject("E_MIR",[&]{masked(Op::Shr,7,2,Type::integer(8));});
    reject("E_MIR",[&]{masked(Op::Shr,16,2,source);});
    reject("E_MIR",[&]{masked(Op::Shr,-1,2,Type::integer(8));});
    reject("E_MIR",[&]{masked(Op::Shl,8,2,Type::integer(8));});
    // The loop can forward its parameter, a fresh mask or unchecked input.
    auto loop_mask=[&](Reg back,int mask,bool disconnected=false,Op op=Op::BitAnd) {
        auto from=Type::integer(16);
        Function f{"loop_mask",{{0,from},{1,Type::boolean()}},source,{
            {{},{{{2,from},Op::Constant,{},number(from,255),{},site},
                 {{3,from},Op::BitAnd,{0,2},{},{},site}},
                {ExitKind::Jump,{},{{1,{3}}},site}},
            {{{4,from}},{{{5,from},Op::Constant,{},number(from,mask),{},site},
                         {{6,from},op,{0,5},{},{},site}},
                {ExitKind::Branch,1,{{1,{back}},{2,{4}}},site}},
            {{{7,from}},{{{8,source},Op::ConvertExact,{7},{},{},site}},
                {ExitKind::Return,8,{},site}}},site};
        if (disconnected)
            f.blocks.push_back({{{9,from}},{},{ExitKind::Branch,1,{{3,{9}},{2,{9}}},site}});
        return VerifiedModule::verify({{f}});
    };
    // A one-bit arithmetic result can still be negative. The wider
    // nonnegative entry mask must not hide this on the second visit.
    reject("E_MIR",[&]{loop_mask(6,15,false,Op::Shr);});
    (void)loop_mask(4,256);
    (void)loop_mask(6,127);
    reject("E_MIR",[&]{loop_mask(6,256);});
    reject("E_MIR",[&]{loop_mask(0,255);});
    reject("E_MIR",[&]{loop_mask(4,255,true);});
    // Forwarding with OR can preserve a bound. A positive shift on
    // the same backedge can grow past it after arbitrarily many trips.
    auto loop_pack=[&](Op op,int value) {
        auto word=Type::natural(32);
        Function f{"loop_pack",{{0,source},{1,Type::boolean()}},source,{
            {{},{{{2,word},Op::ConvertExact,{0},{},{},site}},
                {ExitKind::Jump,{},{{1,{2}}},site}},
            {{{3,word}},{{{4,word},Op::Constant,{},number(word,value),{},site},
                         {{5,word},op,{3,4},{},{},site}},
                {ExitKind::Branch,1,{{1,{5}},{2,{3}}},site}},
            {{{6,word}},{{{7,source},Op::ConvertExact,{6},{},{},site}},
                {ExitKind::Return,7,{},site}}},site};
        return VerifiedModule::verify({{f}});
    };
    (void)loop_pack(Op::BitOr,255);
    (void)loop_pack(Op::Shl,0);
    reject("E_MIR",[&]{loop_pack(Op::BitOr,256);});
    reject("E_MIR",[&]{loop_pack(Op::Shl,1);});
    reject("E_MIR",[&]{loop_pack(Op::Add,1);});
    auto invalid=Type{TypeKind::Bool,1,OverflowPolicy::Saturating};
    reject("E_MIR",[&]{VerifiedModule::verify({{operation(invalid,Op::Equal)}});});
}
void decimal_words() {
    // Use LLVM's decimal rendering as the independent reference for both
    // the interpreter and the little-endian byte path used by native code.
    for (unsigned width=1;width<=65;++width) {
        auto compare=[&](const llvm::APInt& bits) {
            std::uint8_t bytes[9]{};
            for (unsigned offset=0;offset<width;offset+=8)
                bytes[offset/8]=bits.extractBitsAsZExtValue(std::min(8u,width-offset),offset);
            for (auto type:{Type::integer(width),Type::natural(width)}) {
                auto value=Value::integer(type,bits);
                auto expected=value.str();
                check(numeric::format_integer(value)==expected,"interpreter decimal word");
                check(decimal::bits(bytes,width,type.is_signed())==expected,"native decimal word");
                std::uint8_t parsed[9]{};
                check(decimal::parse_fixed(expected,width,type.is_signed(),parsed)==0 &&
                      std::equal(parsed,parsed+(width+7)/8,bytes),"decimal parse round trip");
                if (width<=64) {
                    std::uint64_t word=0;
                    check(decimal::parse_word(expected,width,type.is_signed(),word)==0 &&
                          word==bits.getZExtValue(),"interpreter decimal parse");
                }
            }
        };
        if (width<=12) {
            for (unsigned n=0;n<(1u<<width);++n) compare(llvm::APInt(width,n));
        } else {
            compare(llvm::APInt(width,0));
            compare(llvm::APInt(width,1));
            compare(llvm::APInt::getSignedMinValue(width));
            compare(llvm::APInt::getSignedMaxValue(width));
            compare(llvm::APInt::getMaxValue(width));
            compare(llvm::APInt(width,0xfedcba9876543210ULL,false,true));
        }
    }
}
void decimal_errors() {
    for (unsigned width=1;width<=65;++width) {
        for (bool sign:{false,true}) {
            auto reject_text=[&](std::string_view text,unsigned expected) {
                std::uint8_t bytes[10];
                std::fill_n(bytes,10,0xa5);
                check(decimal::parse_fixed(text,width,sign,bytes)==expected,"decimal error precedence");
                auto count=(width+7)/8;
                check(std::all_of(bytes,bytes+count,[](auto b){return b==0;}) &&
                      bytes[count]==0xa5,"zero only the inactive payload");
            };
            for (auto text:{"","+","-","++1","--0","+-0","-+0"," 1","1 ","0x1","١",
                            "18446744073709551616x","-9999999999999999999999!"})
                reject_text(text,1);
            reject_text(std::string(1000,'0')+"x",1);
            reject_text(std::string(1000,'9'),2);
            reject_text(std::string(1000,'9')+"x",1);
        }
    }
}
void hir_numeric() {
    using namespace lang::hir;
    auto lit=[](Type t,int n){return Expr{ExprKind::Literal,{},{},number(t,n),site};};
    auto name=[](std::string n){return Expr{ExprKind::Name,{},std::move(n),{},site};};
    auto cast=[](Expr expr,Type t){return Expr{ExprKind::Cast,{std::move(expr)},{},{},site,t};};
    auto fn=[](Type result,Expr expression,std::vector<Parameter> params={}){
        return Definition{"f",std::move(params),result,{{StmtKind::Return,{},{},{std::move(expression)},{},{},site}},site};
    };
    Type i16=Type::integer(16), i8=Type::integer(8);
    auto m=hir::compile({fn(i8,cast(lit(i16,-128),i8))});
    check(interpret(m,"f")==number(i8,-128),"literal exact narrowing");
    reject("E_CONVERSION",[&]{hir::compile({fn(i8,cast(lit(i16,128),i8))});});
    reject("E_CONVERSION",[&]{hir::compile({fn(i8,cast(name("x"),i8),{{"x",i16,site}})});});
    auto wrapping=Type::integer(8,OverflowPolicy::Wrapping);
    auto policy=hir::compile({fn(wrapping,cast(name("x"),wrapping),{{"x",i8,site}})});
    check(interpret(policy,"f",{number(i8,-1)})==number(wrapping,-1),"policy type conversion");
    auto mixed=Expr{ExprKind::Add,{lit(i8,1),lit(wrapping,2)},{},{},site};
    reject("E_TYPE",[&]{hir::compile({fn(i8,mixed)});});
    Definition f{"f",{},wrapping,{
        {StmtKind::Var,"x",wrapping,{lit(wrapping,3)},{},{},site},
        {StmtKind::ShlAssign,"x",{},{lit(Type::natural(64),7)},{},{},site},
        {StmtKind::FloorDivAssign,"x",{},{lit(wrapping,2)},{},{},site},
        {StmtKind::Return,{},{},{name("x")},{},{},site}
    },site};
    check(interpret(hir::compile({f}),"f")==number(wrapping,-64),"compound shifts/division follow policy");
}
}
int main() {
    try {
        decimal_words(); decimal_errors(); exhaustive(); shifts_and_division(); conversion(); hir_numeric();
        std::cout<<"Numeric: "<<checks<<" checks, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr<<"FAILED: "<<e.what()<<'\n';
        return 1;
    }
}
