#include <array>
#include "lang/file_runtime.h"
#include "lang/interpreter.hpp"
#include "../src/mir_charge.hpp"
#include "../src/array_bounds.hpp"
#include "../src/verified_checks.hpp"
#include <iostream>
#include <functional>
#include <future>

using namespace lang;
namespace {
const Type i8 = Type::integer(8);
const Type u8 = Type::natural(8);
const Type bool_t = Type::boolean();
const Span site{"test.lsyn", 33, 35};
std::size_t checks = 0;
void check(bool condition, std::string_view message) {
    ++checks;
    if (!condition) throw std::runtime_error(std::string(message));
}
void array_congruences() {
    using detail::array_bounds::Congruence;
    using U=std::uint64_t;
    // Compare against concrete reachable values, including unequal steps
    // and nonzero starting residues, without using gcd in the oracle.
    for (U a=0;a<8;++a) for (U b=0;b<8;++b)
        for (U x=0;x<8;++x) for (U y=0;y<8;++y) {
            const auto one=Congruence{a,0}.join({a+x,0});
            const auto two=Congruence{b,0}.join({b+y,0});
            const auto both=one.join(two);
            for (U i=0;i<8;++i) {
                for (U n:{a+i*x,b+i*y}) {
                    check(both.tighten(n)==n,"join lost a concrete index");
                    check(both.plus(3).tighten(n+3)==n+3,"step lost a concrete index");
                }
            }
        }
    constexpr U max=UINT64_MAX;
    check(Congruence{0,0}.join({max,0})==Congruence{0,max},"wide stride");
    check(Congruence{max-1,max}.plus(max-1)==Congruence{max-2,max},"modular addition");
    check(Congruence{max,0}.plus(1)==Congruence{},"exact checked overflow");
    check(Congruence{1,3}.tighten(9)==7,"nonzero starting residue");
}
void rejects(std::string_view code, const std::function<void()>& test, std::optional<Span> span = {}) {
    ++checks;
    try { test(); }
    catch (const Diagnostic& d) {
        if (d.code == code && (!span || d.span == *span)) return;
        throw std::runtime_error("unexpected diagnostic: " + d.code + " " + d.what());
    }
    throw std::runtime_error("expected diagnostic: " + std::string(code));
}
Instruction constant(Reg r, Value v) { return {{r, v.type}, Op::Constant, {}, std::move(v), {}, site}; }
Instruction op(Reg r, Type type, Op op, std::vector<Reg> args, std::string callee = {}) {
    return {{r, type}, op, std::move(args), {}, std::move(callee), site};
}
Value number(Type type, std::uint64_t value) { return Value::integer(type, llvm::APInt(type.bits, value, false, true)); }
Terminator ret(Reg r) { return {ExitKind::Return, r, {}, site}; }
Terminator jump(BlockId target, std::vector<Reg> args) { return {ExitKind::Jump, {}, {{target, std::move(args)}}, site}; }
Terminator branch(Reg r, Edge yes, Edge no) { return {ExitKind::Branch, r, {std::move(yes), std::move(no)}, site}; }
Function binary(std::string name, Type t, Op opcode) {
    Type result = opcode == Op::Less || opcode == Op::Equal ? bool_t : t;
    return {std::move(name), {{0,t},{1,t}}, result, {{{}, {op(2,result,opcode,{0,1})},ret(2)}}, site};
}
Value eval_binary(Type t, Op opcode, Value a, Value b) {
    auto module = VerifiedModule::verify({{binary("f",t,opcode)}});
    return interpret(module,"f",{a,b});
}
void numeric() {
    // Exhaustive small-width independent range oracle.
    for (Type t : {Type::integer(4), Type::natural(4)}) {
        int lo=t.is_signed()?-8:0, hi=t.is_signed()?7:15;
        for (Op opcode : {Op::Add,Op::Sub,Op::Mul,Op::Less,Op::Equal}) {
            auto m=VerifiedModule::verify({{binary("f",t,opcode)}});
            for (int a=lo; a<=hi; ++a) for (int b=lo; b<=hi; ++b) {
                std::vector<Value> args{number(t,a),number(t,b)};
                if (opcode==Op::Less || opcode==Op::Equal) {
                    check(interpret(m,"f",args)==Value::boolean(opcode==Op::Less?a<b:a==b),"comparison oracle");
                } else {
                    int expected=opcode==Op::Add?a+b:opcode==Op::Sub?a-b:a*b;
                    if (expected<lo || expected>hi)
                        rejects("E_OVERFLOW",[&]{interpret(m,"f",args);},site);
                    else { auto got = interpret(m,"f",args); check(got==number(t,expected),"arithmetic oracle: "+t.str()+" op="+std::to_string(static_cast<int>(opcode))+" a="+std::to_string(a)+" b="+std::to_string(b)+" expected="+std::to_string(expected)+" got="+got.str()); }
                }
            }
        }
    }
    auto wide=Type::integer(257);
    auto a=Value::integer(wide,llvm::APInt::getOneBitSet(257,200));
    auto two=number(wide,2);
    auto v=eval_binary(wide,Op::Mul,a,two);
    check(v.bits==llvm::APInt::getOneBitSet(257,201),"257-bit arithmetic");
    check(number(i8,255).str()=="-1" && number(u8,255).str()=="255","signed printing");
    check(Value::unit().str()=="()" && Value::boolean(false).str()=="false","unit and Bool");
}
Module loop_program() {
    Function loop{"sum",{{0,u8}},u8,{
        {{},{constant(1,number(u8,0)),constant(2,number(u8,1))},jump(1,{0,1,2})},
        {{{3,u8},{4,u8},{5,u8}},{op(6,bool_t,Op::Equal,{3,4})},branch(6,{2,{4}},{3,{3,4,5}})},
        {{{7,u8}},{},ret(7)},
        {{{8,u8},{9,u8},{10,u8}},
         {op(11,u8,Op::Add,{9,8}),op(12,u8,Op::Sub,{8,10})},jump(1,{12,11,10})}
    },site};
    // Sum down to zero compares n with zero, not with accumulator.
    loop.blocks[1].instructions.insert(loop.blocks[1].instructions.begin(),constant(13,number(u8,0)));
    loop.blocks[1].instructions[1].operands={3,13};
    Function wrapper{"main",{},u8,{{{}, {constant(0,number(u8,10)),op(1,u8,Op::Call,{0},"sum")},ret(1)}},site};
    return {{std::move(loop),std::move(wrapper)}};
}
void signed_guard_ranges() {
    // All pairs of nonempty signed four-bit intervals, independently evaluated
    // at every concrete point. No host shift on negative values or large counts.
    const auto t=Type::integer(4);
    for (int lo=-8;lo<=7;++lo) for (int hi=lo;hi<=7;++hi)
    for (int min=-8;min<=7;++min) for (int max=min;max<=7;++max) {
        Function fn{"ranges",{{0,t},{1,t}},t,{{{},{},ret(0)}},site};
        auto& body=fn.blocks.front().instructions;
        auto guard=[&](Reg arg,Op test,int value) {
            const Reg n=2+body.size();
            body.push_back(constant(n,number(t,value)));
            body.push_back(op(n+1,bool_t,test,{arg,n}));
            body.push_back(op(n+2,Type::unit(),Op::Require,{n+1}));
        };
        guard(0,Op::GreaterEqual,lo);
        guard(0,Op::LessEqual,hi);
        guard(1,Op::GreaterEqual,min);
        guard(1,Op::LessEqual,max);
        for (auto code:{Op::Add,Op::Sub,Op::Mul,Op::Shl,Op::Shr})
            body.push_back(op(2+body.size(),t,code,{0,1}));
        body.push_back(op(19,t,Op::Neg,{0}));
        auto module=VerifiedModule::verify({{fn}});
        const auto removed=detail::verify_native_checks(module.function(fn.name));
        bool safe[6]{true,true,true,true,true,true};
        auto fits=[](int v){return -8<=v && v<=7;};
        for (int x=lo;x<=hi;++x) for (int y=min;y<=max;++y) {
            safe[0]&=fits(x+y);
            safe[1]&=fits(x-y);
            safe[2]&=fits(x*y);
            safe[3]&=y>=0 && y<4 && fits(x*(1<<y));
            safe[4]&=y>=0 && y<4;
            safe[5]&=fits(-x);
        }
        for (unsigned j=0;j<6;++j)
            check(removed.contains(14+j)==safe[j],"signed interval guard matches concrete inputs");
    }
}
void native_guard_joins() {
    auto guards=[](const Function& fn) {
        auto module=VerifiedModule::verify({{fn}});
        return detail::verify_native_checks(module.function(fn.name));
    };
    // Concrete oracle over every 4-bit input. Exercise both edge orientations,
    // a forwarded block parameter and a direct reference to the global input.
    const auto t=Type::natural(4);
    for (auto cmp:{Op::Less,Op::LessEqual,Op::Greater,Op::GreaterEqual})
        for (bool reverse:{false,true}) for (unsigned cap=0;cap<16;++cap)
        for (auto code:{Op::Add,Op::Sub,Op::Mul,Op::Shl,Op::Shr}) for (unsigned k=0;k<16;++k) {
            Function fn{"guarded",{{0,t}},t,{
                {{},{constant(1,number(t,cap)),op(2,bool_t,cmp,{Reg(reverse),Reg(!reverse)})},
                    branch(2,{1,{0}},{2,{}})},
                {{{3,t}},{constant(4,number(t,k)),op(5,t,code,{3,4})},ret(5)},
                {{},{constant(6,number(t,k)),op(7,t,code,{0,6})},ret(7)}},site};
            const auto removed=guards(fn);
            bool reached[2]{},safe[2]{true,true};
            for (unsigned x=0;x<16;++x) {
                unsigned a=reverse?cap:x,b=reverse?x:cap;
                bool yes=cmp==Op::Less?a<b:cmp==Op::LessEqual?a<=b:cmp==Op::Greater?a>b:a>=b;
                reached[yes]=true;
                safe[yes]&=code==Op::Add?x+k<16:code==Op::Sub?x>=k:code==Op::Mul?x*k<16:
                    code==Op::Shl?k<4 && (x<<k)<16:k<4;
            }
            for (bool yes:{false,true}) if (reached[yes])
                check(removed.contains(yes?5:7)==safe[yes],"verified unsigned branch guard");
        }
    Function parallel{"join",{{0,u8}},u8,{
        {{},{constant(1,number(u8,8)),op(2,bool_t,Op::Less,{0,1})},
            branch(2,{1,{0}},{1,{1}})},
        {{{3,u8}},{constant(4,number(u8,16)),op(5,u8,Op::Mul,{3,4})},ret(5)}},site};
    check(guards(parallel).contains(5),"join accepts two safe incoming bounds");
    parallel.blocks[0].exit.edges[1].arguments={0};
    check(!guards(parallel).contains(5),"parallel edge invalidates arithmetic guard");

    // Reaching the body initially at zero does not authorize an unchecked
    // increment on later iterations. A fresh comparison can make it safe.
    Function loop{"loop",{{0,bool_t}},u8,{
        {{},{constant(1,number(u8,0))},jump(1,{1})},
        {{{2,u8}},{constant(3,number(u8,1)),op(4,u8,Op::Add,{2,3})},branch(0,{1,{4}},{2,{4}})},
        {{{5,u8}},{},ret(5)}},site};
    check(!guards(loop).contains(4),"backedge revokes initial addition guard");
}
void array_bound_joins() {
    const auto index=Type::natural(64);
    auto elided=[](const Function& f,Reg access) {
        auto module=VerifiedModule::verify({{f}});
        return detail::proven_array_indices(module.function(f.name)).contains(access);
    };
    // Two edges from one comparison lead to the same block parameter.
    Function parallel{"parallel",{{0,Type::array(u8,4)},{1,index}},u8,{
        {{},{constant(2,number(index,4)),op(3,bool_t,Op::Less,{1,2}),
             constant(4,number(index,0))},branch(3,{1,{1}},{1,{4}})},
        {{{5,index}},{op(6,u8,Op::Index,{0,5})},ret(6)}},site};
    check(elided(parallel,6),"guard or zero bounds both edges");
    parallel.blocks[0].exit.edges[1].arguments={1};
    check(!elided(parallel,6),"parallel false edge invalidates bound");

    // Two branches sharing one successor still supply different inputs.
    // Verify both orientations at zero and the maximum, and equality.
    detail::IndexFlow flow;
    for (auto cmp:{Op::Less,Op::LessEqual,Op::Greater,Op::GreaterEqual}) {
        for (auto limit:{std::uint64_t{0},std::uint64_t{UINT64_MAX}}) {
            auto f=parallel;
            f.blocks[0].exit.edges[1].arguments={4};
            f.blocks[0].instructions[0]=constant(2,number(index,limit));
            f.blocks[0].instructions[1].op=cmp;
            auto module=VerifiedModule::verify({{f}});
            detail::proven_array_indices(module.function(f.name),&flow);
            const bool yes=cmp==Op::Less?limit!=0:cmp==Op::Greater?limit!=UINT64_MAX:true;
            const bool no=cmp==Op::GreaterEqual?limit!=0:cmp==Op::LessEqual?limit!=UINT64_MAX:true;
            check(flow.possible(0,0)==yes && flow.possible(0,1)==no,"parallel edge identities");
        }
    }

    // The short path first proves x < 0 impossible. Once the longer
    // path supplies 4 the true edge must reopen, including its successors.
    Function reopen{"reopen",{{0,bool_t},{1,index}},index,{
        {{},{constant(2,number(index,0))},branch(0,{1,{2,1}},{2,{1}})},
        {{{3,index},{4,index}},{op(5,bool_t,Op::Less,{4,3})},branch(5,{3,{4}},{4,{3}})},
        {{{6,index}},{constant(7,number(index,4))},jump(1,{7,6})},
        {{{8,index}},{},jump(4,{8})},
        {{{9,index}},{},ret(9)}},site};
    auto module=VerifiedModule::verify({{reopen}});
    detail::proven_array_indices(module.function(reopen.name),&flow);
    check(flow.possible(1,0) && flow.possible(1,1) && flow.possible(3,0),"reopen a late edge");

    // Successively longer paths deliver larger indices to one read.
    // Even after the work limit is reached, the last path must be safe.
    for (unsigned count:{3u,12u}) {
        Function f{"delayed",{{0,Type::array(u8,count-1)}},u8,{},site};
        for (unsigned i=0;i<count;++i) {
            const Reg value=1+i;
            Terminator end=jump(count,{value});
            if (i+1<count) {
                const Reg flag=100+i;
                f.parameters.push_back({flag,bool_t});
                end=branch(flag,{count,{value}},{i+1,{}});
            }
            f.blocks.push_back({{},{constant(value,number(index,i))},end});
        }
        f.blocks.push_back({{{200,index}},{op(201,u8,Op::Index,{0,200})},ret(201)});
        check(!elided(f,201),"late incoming value requires a checked read");
    }
}
void control() {
    auto m=VerifiedModule::verify(loop_program());
    check(interpret(m,"main")==number(u8,55),"loop-carried data and call");
    check(interpret(m,"sum",{number(u8,0)})==number(u8,0),"untaken branch");
    rejects("E_LIMIT",[&]{interpret(m,"main",{},ExecutionLimits{10,100});});
    rejects("E_LIMIT",[&]{interpret(m,"main",{},ExecutionLimits{100,1});},site);
    rejects("E_ARGUMENT",[&]{interpret(m,"sum",{number(i8,1)});},site);
    rejects("E_ARGUMENT",[&]{interpret(m,"sum");},site);
    rejects("E_FUNCTION",[&]{interpret(m,"missing");});
    // Same target: values selected by edge, not merely by target ID.
    Function f{"choose",{{0,bool_t},{1,u8},{2,u8}},u8,
        {{{},{},branch(0,{1,{1}},{1,{2}})},{{{3,u8}},{},ret(3)}},site};
    auto choices=VerifiedModule::verify({{f}});
    check(interpret(choices,"choose",{Value::boolean(true),number(u8,11),number(u8,22)})==number(u8,11),"true edge");
    check(interpret(choices,"choose",{Value::boolean(false),number(u8,11),number(u8,22)})==number(u8,22),"false edge");
    Function rec{"rec",{},Type::unit(),{{{}, {op(0,Type::unit(),Op::Call,{},"rec")},ret(0)}},site};
    auto recursive=VerifiedModule::verify({{rec}});
    rejects("E_LIMIT",[&]{interpret(recursive,"rec",{},ExecutionLimits{10000,2048});},site);
}
void invalid() {
    auto bad = [&](auto edit) {
        auto m=loop_program();
        edit(m);
        rejects("E_MIR",[&]{VerifiedModule::verify(std::move(m));},site);
    };
    bad([](auto& m){m.functions[1].name="sum";});
    bad([](auto& m){m.functions[0].blocks[0].parameters.push_back({99,u8});});
    bad([](auto& m){m.functions[0].blocks[0].instructions[1].result.id=1;});
    bad([](auto& m){m.functions[0].blocks[1].instructions[1].operands={3,1};});
    bad([](auto& m){m.functions[0].blocks[1].exit.value=3;});
    bad([](auto& m){m.functions[0].blocks[0].exit.edges[0].arguments.pop_back();});
    bad([](auto& m){m.functions[0].blocks[0].exit.edges[0].target=0;});
    bad([](auto& m){m.functions[0].blocks[0].exit.edges[0].target=99;});
    bad([](auto& m){m.functions[1].blocks[0].instructions[1].callee="absent";});
    bad([](auto& m){m.functions[1].blocks[0].instructions[1].operands.clear();});
    bad([](auto& m){m.functions[1].blocks[0].instructions[0].literal->bits=llvm::APInt(7,1);});
    bad([](auto& m){m.functions[1].result=i8;});
    bad([](auto& m){m.functions[0].blocks[3].instructions[0].result.type=i8;});
    bad([](auto& m){m.functions[0].blocks[3].instructions[0].operands={11,8};});
    rejects("E_LIMIT",[]{VerifiedModule::verify({{binary("f",Type::integer(257),Op::Add)}},VerifyLimits{256});},site);
}
void aggregate_verification() {
    auto pair=Type::tuple({u8,bool_t});
    auto value=Value::tuple({number(u8,42),Value::boolean(true)});
    check(value.type==pair && value.well_formed() && value.str()=="(42, true)","tuple representation");
    check(pair.str()=="(UInt[8], Bool)" && Type::tuple({u8}).str()=="(UInt[8],)","canonical type representation");
    Instruction project{{1,u8},Op::Project,{0},{},{},site,0};
    Function f{"first",{{0,pair}},u8,{{{},{project},ret(1)}},site};
    auto m=VerifiedModule::verify({{f}});
    check(interpret(m,"first",{value})==number(u8,42),"verified tuple projection");
    auto bad=[&](auto edit) {
        auto copy=f; edit(copy); rejects("E_MIR",[&]{VerifiedModule::verify({{copy}});},site);
    };
    bad([](auto& f){f.blocks[0].instructions[0].index.reset();});
    bad([](auto& f){f.blocks[0].instructions[0].index=2;});
    bad([](auto& f){f.blocks[0].instructions[0].index=1;});
    bad([](auto& f){f.parameters[0].type=u8;});
    bad([](auto& f){f.blocks[0].instructions[0].op=Op::Not;});
    bad([](auto& f){f.parameters[0].type=Type::tuple({});});
    bad([](auto& f){f.parameters[0].type.elements[0].elements.push_back(u8);});
    auto malformed=value; malformed.elements[1]=number(u8,1);
    rejects("E_ARGUMENT",[&]{interpret(m,"first",{malformed});},site);
    malformed=value; malformed.bits=llvm::APInt(1,1);
    rejects("E_ARGUMENT",[&]{interpret(m,"first",{malformed});},site);
    rejects("E_VALUE",[]{Value::tuple({});});
    auto make=Function{"make",{{0,u8},{1,bool_t}},pair,{{{},{op(2,pair,Op::Tuple,{0,1})},ret(2)}},site};
    check(interpret(VerifiedModule::verify({{make}}),"make",value.elements)==value,"tuple MIR construction");
    auto wrong=make; wrong.blocks[0].instructions[0].operands={1,0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{wrong}});},site);
    auto deep=u8;
    for (std::size_t i=0;i<180;++i) deep=Type::tuple({std::move(deep)});
    check(deep.well_formed(),"deep structural type");
    auto many=Type::tuple(std::vector<Type>(5000,u8));
    check(many.well_formed(),"wide structural type");
    many.elements.back().bits=0;
    check(!many.well_formed(),"wide type still validates last field");
    auto wide=Type::tuple({Type::integer(257)});
    Function id{"wide",{{0,wide}},wide,{{{},{},ret(0)}},site};
    rejects("E_LIMIT",[&]{VerifiedModule::verify({{id}},VerifyLimits{256});},site);
}
void named_product_verification() {
    auto r=Type::record({"z","a"},{u8,bool_t});
    check(r==Type::record({"a","z"},{bool_t,u8}) && r.str()=="record(a: Bool, z: UInt[8])","structural record order canonicalized");
    auto point=Type::structure("Point",{"x","valid"},{u8,bool_t},{true,false});
    auto other=Type::structure("Other",{"x","valid"},{u8,bool_t},{true,false});
    auto value=Value::product(point,{number(u8,7),Value::boolean(true)});
    check(point!=other && point!=r && value.str()=="Point(x = 7, valid = true)","nominal value identity");
    check(Type::structure("Empty",{},{}).well_formed() && Type::structure("Empty",{},{})!=Type::unit(),"empty structure is not Unit");
    check(!Type::named("Point").well_formed(),"unresolved named reference cannot enter MIR");
    check(!Type::record({"x","x"},{u8,u8}).well_formed(),"duplicate structural fields rejected");
    auto change=Instruction{{2,point},Op::ReplaceField,{0,1},{},{},site,0};
    Function update{"update",{{0,point},{1,u8}},point,{{{},{change},ret(2)}},site};
    auto m=VerifiedModule::verify({{update}});
    check(interpret(m,"update",{value,number(u8,9)})==Value::product(point,{number(u8,9),Value::boolean(true)}),"field replacement produces new value");
    check(value.elements[0]==number(u8,7),"field replacement preserves earlier snapshots");
    auto bad=update; bad.blocks[0].instructions[0].index=1;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=update; bad.parameters[0].type=Type::named("Point");
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto text=Type::text();
    auto row=Type::structure("Row",{"key","data"},{text,text},{true,false});
    auto data=Value::blob(text,"12345");
    auto old=Value::product(row,{Value::blob(text,"x"),data});
    auto key=Value::blob(text,"new");
    auto replace=Instruction{{2,row},Op::ReplaceField,{0,1},{},{},site,0};
    Function edit{"edit",{},row,{{{},{constant(0,old),constant(1,key),replace},ret(2)}},site};
    // Original row costs 6 and the new key 3. Moving the row releases
    // the old key, moving the key avoids a second charge for its 3 bytes.
    for (unsigned mask=0;mask<4;++mask) {
        auto test=edit;
        auto& moves=test.blocks[0].instructions[2].transferred;
        if (mask&1) moves.push_back(0);
        if (mask&2) moves.push_back(1);
        ExecutionLimits limits;
        limits.blob_live_bytes=std::array<std::size_t,4>{17,11,14,9}[mask];
        ExecutionMetrics metrics;
        auto vm=VerifiedModule::verify({{test}});
        check(interpret(vm,"edit",{},limits,&metrics)==Value::product(row,{key,data}) &&
              metrics.peak_blob_bytes==limits.blob_live_bytes,"independent field replacement transfers");
        --limits.blob_live_bytes;
        rejects("E_LIMIT",[&]{interpret(vm,"edit",{},limits);},site);
    }
    for (auto index:{0u,1u}) {
        auto invalid=edit;
        invalid.blocks[0].instructions[2].transferred={index};
        invalid.blocks[0].instructions.push_back(op(3,index?Type::natural(64):text,index?Op::ByteLength:Op::Project,{index}));
        if (!index) invalid.blocks[0].instructions.back().index=0;
        rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
        auto parameter=update;
        parameter.blocks[0].instructions[0].transferred={index};
        rejects("E_MIR",[&]{VerifiedModule::verify({{parameter}});},site);
    }
    auto conflicting=Type::structure("Point",{"x"},{u8});
    Function identity{"identity",{{0,conflicting}},conflicting,{{{},{},ret(0)}},site};
    rejects("E_MIR",[&]{VerifiedModule::verify({{update,identity}});},site);
    auto malformed=value; malformed.type=other;
    rejects("E_ARGUMENT",[&]{interpret(m,"update",{malformed,number(u8,9)});},site);
}
void sum_verification() {
    auto t=Type::sum("Choice",{"None","Some"},{{},{"value"}},{{},{u8}});
    auto none=Value::variant(t,0,{}),some=Value::variant(t,1,{number(u8,42)});
    check(t.well_formed() && none.str()=="Choice.None" && some.str()=="Choice.Some(value = 42)" && none!=some,"canonical tagged values");
    rejects("E_VALUE",[&]{Value::variant(t,2,{});});
    rejects("E_VALUE",[&]{Value::variant(t,0,{number(u8,42)});});
    rejects("E_VALUE",[&]{Value::variant(t,1,{Value::boolean(true)});});
    check(!Type::sum("Bad",{"X","X"},{{},{}},{{},{}}).well_formed(),"duplicate tag names rejected");
    Instruction project{{1,u8},Op::VariantProject,{0},{},{},site,0,1};
    Function f{"payload",{{0,t}},u8,{{{},{project},ret(1)}},site};
    auto m=VerifiedModule::verify({{f}});
    check(interpret(m,"payload",{some})==number(u8,42),"checked active payload projection");
    rejects("E_VARIANT",[&]{interpret(m,"payload",{none});},site);
    auto bad=f; bad.blocks[0].instructions[0].variant=0;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f; bad.blocks[0].instructions[0].index=1;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f; bad.blocks[0].instructions[0].variant.reset();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.blocks[0].instructions[0].transferred={0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto bytes=Type::bytes();
    auto option=Type::option(bytes);
    auto data=Value::blob(bytes,"abcd");
    auto wrapped=Value::variant(option,1,{data});
    Instruction unwrap{{1,bytes},Op::VariantProject,{0},{},{},site,0,1};
    unwrap.transferred={0};
    Function move{"move",{},bytes,{{{},{constant(0,wrapped),unwrap},ret(1)}},site};
    ExecutionLimits tight;
    tight.blob_live_bytes=4;
    check(interpret(VerifiedModule::verify({{move}}),"move",{},tight)==data,"single payload moves within existing charge");
    bad=move;bad.blocks[0].instructions.back().transferred.clear();
    rejects("E_LIMIT",[&]{interpret(VerifiedModule::verify({{bad}}),"move",{},tight);});
    bad=move;bad.blocks[0].instructions.back().transferred={0,0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=move;bad.blocks[0].instructions.push_back(Instruction{{2,bool_t},Op::IsVariant,{0},{},{},site,1});
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Instruction wrap{{1,option},Op::MakeVariant,{0},{},{},site,1};
    wrap.transferred={0};
    Function pack{"pack",{},option,{{{},{constant(0,data),wrap},ret(1)}},site};
    check(interpret(VerifiedModule::verify({{pack}}),"pack",{},tight)==wrapped,
          "constructor retains one payload charge");
    bad=pack;bad.blocks[0].instructions.back().transferred.clear();
    rejects("E_LIMIT",[&]{interpret(VerifiedModule::verify({{bad}}),"pack",{},tight);});
    bad=pack;bad.blocks[0].instructions.back().transferred={1};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=pack;bad.blocks[0].instructions.back().transferred={0,0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=pack;bad.blocks[0].instructions.push_back(op(2,Type::natural(64),Op::ByteLength,{0}));
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=pack;bad.parameters={{0,bytes}};bad.blocks[0].instructions.erase(bad.blocks[0].instructions.begin());
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=pack;bad.blocks[0].instructions.back().index=0;bad.blocks[0].instructions.back().operands.clear();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto pair=Type::sum("Pair",{"Both"},{{"left","right"}},{{bytes,bytes}});
    bad=pack;bad.result=pair;
    bad.blocks[0].instructions.back().result.type=pair;
    bad.blocks[0].instructions.back().index=0;
    bad.blocks[0].instructions.back().operands={0,0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto both=move;
    both.blocks[0].instructions[0]=constant(0,Value::variant(pair,0,{data,data}));
    both.blocks[0].instructions.back().variant=0;
    both.blocks[0].instructions.back().index=1;
    both.blocks[0].instructions.push_back(constant(2,data));
    tight.blob_live_bytes=8;
    check(interpret(VerifiedModule::verify({{both}}),"move",{},tight)==data,
          "variant projection releases the other occurrence before the next allocation");
    bad=both;bad.blocks[0].instructions[1].transferred.clear();
    rejects("E_LIMIT",[&]{interpret(VerifiedModule::verify({{bad}}),"move",{},tight);});
    bad=both;bad.blocks[0].instructions[1].index=2;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto tuple=both;
    tuple.blocks[0].instructions[0]=constant(0,Value::tuple({data,data}));
    auto& projection=tuple.blocks[0].instructions[1];
    projection.op=Op::Project;
    projection.variant.reset();
    check(interpret(VerifiedModule::verify({{tuple}}),"move",{},tight)==data,
          "tuple projection releases the other occurrence before the next allocation");
    bad=tuple;bad.blocks[0].instructions[1].transferred={1};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=tuple;bad.blocks[0].instructions[1].transferred={0,0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=tuple;bad.blocks[0].instructions.push_back(Instruction{{3,bytes},Op::Project,{0},{},{},site,0});
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto parameter=tuple;parameter.parameters={{0,Type::tuple({bytes,bytes})}};
    parameter.blocks[0].instructions.erase(parameter.blocks[0].instructions.begin());
    check(interpret(VerifiedModule::verify({{parameter}}),"move",{Value::tuple({data,data})},tight)==data,
          "terminal input projection transfers the selected occurrence");
    bad=parameter;bad.borrowed_parameters={true};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=parameter;bad.blocks[0].exit=jump(1,{1});
    bad.blocks.push_back({{{3,bytes}},{},ret(3)});
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=parameter;bad.blocks[0].instructions.push_back(Instruction{{3,bytes},Op::Project,{0},{},{},site,0});
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto tagged=both;tagged.parameters={{0,pair}};
    tagged.blocks[0].instructions.erase(tagged.blocks[0].instructions.begin());
    check(interpret(VerifiedModule::verify({{tagged}}),"move",{Value::variant(pair,0,{data,data})},tight)==data,
          "terminal variant input releases unselected fields once");
    bad=tagged;bad.borrowed_parameters={true};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto len=Type::natural(64);
    Function count{"count",{{0,bytes},{1,u8}},len,{{{},{op(2,len,Op::CountByte,{0,1})},ret(2)}},site};
    check(interpret(VerifiedModule::verify({{count}}),"count",{data,number(u8,97)})==number(len,1),"byte counting");
    bad=count;bad.parameters[0].type=Type::text();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=count;bad.parameters[1].type=i8;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=count;bad.blocks[0].instructions[0].operands.pop_back();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Function make{"make",{{0,u8}},t,{{{},{Instruction{{1,t},Op::MakeVariant,{0},{},{},site,1}},ret(1)}},site};
    check(interpret(VerifiedModule::verify({{make}}),"make",{number(u8,42)})==some,"MIR variant constructor");
    Function test{"test",{{0,t}},bool_t,{{{},{Instruction{{1,bool_t},Op::IsVariant,{0},{},{},site,1}},ret(1)}},site};
    auto tested=VerifiedModule::verify({{test}});
    check(interpret(tested,"test",{some})==Value::boolean(true) && interpret(tested,"test",{none})==Value::boolean(false),"tag test");
    auto malformed=some; malformed.bits=llvm::APInt(32,3);
    rejects("E_ARGUMENT",[&]{interpret(tested,"test",{malformed});},site);
    Function fail_match{"failure",{},u8,{{{},{},{ExitKind::MatchFailure,{},{},site}}},site};
    rejects("E_MATCH",[&]{interpret(VerifiedModule::verify({{fail_match}}),"failure");},site);
}
void contract_verification() {
    auto unit=Type::unit();
    for (auto [opcode,code]:std::vector<std::pair<Op,std::string_view>>{{Op::Require,"E_PRECONDITION"},{Op::Ensure,"E_POSTCONDITION"},{Op::Assert,"E_ASSERT"}}) {
        Function f{"check",{{0,bool_t}},unit,{{{},{op(1,unit,opcode,{0})},ret(1)}},site};
        if (opcode==Op::Assert) f.blocks[0].instructions[0].diagnostic="message";
        auto verified=VerifiedModule::verify({{f}});
        check(interpret(verified,"check",{Value::boolean(true)})==Value::unit(),"verified check yields Unit");
        rejects(code,[&]{interpret(verified,"check",{Value::boolean(false)});},site);
        auto bad=f; bad.blocks[0].instructions[0].operands.clear();
        rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
        bad=f; bad.parameters[0].type=u8;
        rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
        bad=f; bad.blocks[0].instructions[0].result.type=bool_t;
        rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
        if (opcode!=Op::Assert) {
            bad=f; bad.blocks[0].instructions[0].diagnostic="wrong metadata";
            rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
        }
    }
}

void refinement_verification() {
    auto p=Type::distinct("Percent",u8,IntegerRange{llvm::APInt(8,0),llvm::APInt(8,100)});
    Function wrap{"wrap",{{0,u8}},p,{{{},{op(1,p,Op::WrapDistinct,{0})},ret(1)}},site};
    auto verified=VerifiedModule::verify({{wrap}});
    check(interpret(verified,"wrap",{number(u8,100)})==Value::distinct(p,number(u8,100)),"verified distinct construction");
    rejects("E_CONSTRAINT",[&]{interpret(verified,"wrap",{number(u8,101)});},site);
    auto bad=wrap; bad.blocks[0].instructions[0].op=Op::Product;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Function unwrap{"unwrap",{{0,p}},u8,{{{},{op(1,u8,Op::UnwrapDistinct,{0})},ret(1)}},site};
    auto unwrapped=VerifiedModule::verify({{unwrap}});
    check(interpret(unwrapped,"unwrap",{Value::distinct(p,number(u8,42))})==number(u8,42),"verified distinct projection");
    Value forged{p,llvm::APInt(1,0),{number(u8,101)}};
    rejects("E_ARGUMENT",[&]{interpret(unwrapped,"unwrap",{forged});});
    bad=unwrap; bad.blocks[0].instructions[0].op=Op::Project; bad.blocks[0].instructions[0].index=0;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Function literal{"literal",{},p,{{{},{constant(0,forged)},ret(0)}},site};
    rejects("E_MIR",[&]{VerifiedModule::verify({{literal}});},site);
    auto s=Type::structure("Window",{"start","end"},{u8,u8},{true,false});
    s.invariants.push_back({0,1,{},Relation::LessEqual});
    Function construct{"construct",{{0,u8},{1,u8}},s,{{{},{op(2,s,Op::Product,{0,1})},ret(2)}},site};
    auto window=VerifiedModule::verify({{construct}});
    auto v=interpret(window,"construct",{number(u8,20),number(u8,40)});
    rejects("E_INVARIANT",[&]{interpret(window,"construct",{number(u8,40),number(u8,20)});},site);
    Function update{"update",{{0,s},{1,u8}},s,{{{},{op(2,s,Op::ReplaceField,{0,1})},ret(2)}},site};
    update.blocks[0].instructions[0].index=0;
    auto updated=VerifiedModule::verify({{update}});
    rejects("E_INVARIANT",[&]{interpret(updated,"update",{v,number(u8,41)});},site);
    s.invariants[0].right=99;
    check(!s.well_formed(),"reject out-of-bounds invariant reference");
    auto label=Type::structure("Label",{"name"},{Type::text()});
    label.invariants.push_back({0,{},{},Relation::NonEmpty});
    check(label.well_formed(),"nonempty Text predicate");
    label.invariants[0].right=0;
    check(!label.well_formed(),"unary invariant cannot take a second field");
    label.invariants[0].right.reset();
    label.invariants[0].constant=llvm::APInt(1,0);
    check(!label.well_formed(),"unary invariant cannot take a constant");
    label.invariants[0].constant.reset();
    label.elements[0]=Type::boolean();
    check(!label.well_formed(),"emptiness requires a blob");
    label.elements[0]=Type::text();
    auto& measured=label.invariants[0];
    measured.left_measure=FieldMeasure::ScalarLength;
    check(!label.well_formed(),"emptiness cannot be applied to a measured integer");
    measured.relation=Relation::LessEqual;
    measured.constant=llvm::APInt(64,1);
    check(label.well_formed(),"scalar length has UInt[64] type");
    auto byte_label=label;
    byte_label.invariants[0].left_measure=FieldMeasure::ByteLength;
    check(byte_label!=label,"different invariant length units affect type identity");
    measured.right_measure=FieldMeasure::ByteLength;
    check(!label.well_formed(),"cannot measure the right constant");
    measured.right_measure=FieldMeasure::Value;
    measured.constant=llvm::APInt(8,1);
    check(!label.well_formed(),"wrong invariant length width");
    measured.constant=llvm::APInt(64,1);
    label.elements[0]=Type::bytes();
    check(!label.well_formed(),"scalar length rejects Bytes");
    measured.left_measure=static_cast<FieldMeasure>(99);
    check(!label.well_formed(),"unknown invariant measure");
    auto malformed=Type::structure("Malformed",{"value"},{Type::big_integer()});
    malformed.invariants.push_back({0,{},llvm::APInt::getZeroWidth(),Relation::Equal});
    check(!malformed.well_formed(),"reject zero-width arbitrary Int invariant constant");
    malformed.invariants[0].constant=llvm::APInt(8,1);
    check(!malformed.well_formed(),"reject noncanonical arbitrary Int invariant constant");
}

void checked_conversion_verification() {
    auto big=Type::big_integer();
    auto bound=Type::distinct("Positive",big,IntegerRange{llvm::APInt(2,1),{}});
    check(bound.well_formed(),"open upper bound Int");
    auto malformed=bound;
    malformed.range->low=llvm::APInt(8,1);
    check(!malformed.well_formed(),"noncanonical Int endpoint");
    malformed=bound;malformed.range->high=llvm::APInt(1,0);
    check(!malformed.well_formed(),"empty Int interval");
    malformed=bound;malformed.range->low.reset();
    check(!malformed.well_formed(),"range with no endpoints is not canonical");
    auto result=Type::conversion_result(bound);
    Function f{"convert",{{0,i8}},result,{{{},{op(1,result,Op::TryConvert,{0})},ret(1)}},site};
    auto vm=VerifiedModule::verify({{f}});
    check(interpret(vm,"convert",{number(i8,1)}).str()=="Result[Positive, ConversionError].Ok(value = Positive(1))","MIR checked wrapper");
    check(interpret(vm,"convert",{number(i8,255)}).str()=="Result[Positive, ConversionError].Err(error = ConversionError.ConstraintViolation)","MIR constraint failure is value");
    auto bad=f;bad.parameters[0].type=bool_t;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.result=bad.blocks[0].instructions[0].result.type=Type::conversion_result(bool_t);
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.result=bad.blocks[0].instructions[0].result.type=bound;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
}

void checked_construction_verification() {
    auto window=Type::structure("Window",{"low","high"},{u8,u8});
    window.invariants.push_back({0,1,{},Relation::LessEqual});
    auto result=Type::construction_result(window);
    Function f{"create",{{0,u8},{1,u8}},result,{{{},{op(2,result,Op::TryConstruct,{0,1})},ret(2)}},site};
    auto verified=VerifiedModule::verify({{f}});
    check(interpret(verified,"create",{number(u8,1),number(u8,2)}).bits.isZero(),"MIR checked structure success");
    auto err=interpret(verified,"create",{number(u8,2),number(u8,1)});
    check(!err.bits.isZero() && err.elements[0].bits.getZExtValue()==1,"MIR invariant error variant");
    auto bad=f; bad.blocks[0].instructions[0].operands.pop_back();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.parameters[1].type=bool_t;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.result=bad.blocks[0].instructions[0].result.type=Type::conversion_result(window);
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.result=bad.blocks[0].instructions[0].result.type=Type::construction_result(Type::tuple({u8,u8}));
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto nested=Type::result(u8,bool_t);
    auto guarded=Type::structure("Guarded",{"flag","payload"},{bool_t,nested});
    guarded.invariants.push_back({0,{},llvm::APInt(1,1),Relation::Equal});
    auto guarded_result=Type::construction_result(guarded);
    Function drop{"drop",{{0,bool_t},{1,nested}},guarded_result,
        {{{},{op(2,guarded_result,Op::TryConstruct,{0,1})},ret(2)}},site};
    rejects("E_MIR",[&]{VerifiedModule::verify({{drop}});},site);
}

void shared_capture_release() {
    const auto thunk=Type::callable({},Type::unit());
    const auto box=Type::shared(Type::tuple({thunk}));
    auto chain=[&](Value root) {
        for (unsigned i=0;i<4096;++i) {
            auto captured=Value::tuple({std::move(root)});
            root=Value::closure(thunk,1,Value::shared(box,std::move(captured)));
        }
        return root;
    };
    auto base=Value::callable(thunk,0);
    auto snapshot=chain(base);
    std::weak_ptr<const ListStorage> held=snapshot.elements.at(0).list_storage;
    auto branch=[&] {
        auto tip=chain(snapshot);
        detail::MIRCharge charge;
        charge.value(tip);
        auto used=charge.total();
        charge.value(tip);
        return used && charge.total()<2*used;
    };
    auto first=std::async(std::launch::async,branch);
    auto second=std::async(std::launch::async,branch);
    check(first.get() && second.get(),"shared capture storage charged once per traversal");
    check(!held.expired(),"worker releases preserve the shared tail");
    snapshot=base;
    check(held.expired(),"final release drops shared tail");
}
void blob_verification() {
    auto text=Type::text(),bytes=Type::bytes();
    auto invalid=Value{ text,llvm::APInt(1,0),{},"\xff"};
    check(!invalid.well_formed(),"Text rejects invalid UTF-8");
    check(Value::blob(bytes,"\xff").well_formed(),"Bytes permits arbitrary byte");
    auto disguised=Value::unit();disguised.data="hidden";
    check(!disguised.well_formed(),"nonblob cannot carry hidden bytes");
    Function f{"concat",{{0,text},{1,text}},text,{{{},{op(2,text,Op::Add,{0,1})},ret(2)}},site};
    auto m=VerifiedModule::verify({{f}});
    auto a=Value::blob(text,"é"),b=Value::blob(text,"😀");
    {
        auto u64=Type::natural(64);
        Function reuse{"reuse",{},text,{{{},{constant(0,b),op(1,u64,Op::ByteLength,{0}),constant(2,b)},ret(2)}},site};
        // Never trust a stale plan from a previously verified and edited block.
        reuse.blocks[0].releases={{0,2}};
        auto vm=VerifiedModule::verify({{reuse}});
        ExecutionLimits limits;limits.blob_live_bytes=4;
        ExecutionMetrics metrics;
        check(interpret(vm,"reuse",{},limits,&metrics)==b && metrics.peak_blob_bytes==4,
              "last local use frees its charge before the next allocation");
        Function select{"select",{{0,Type::boolean()}},text,{
            {{},{constant(1,b),op(2,u64,Op::ByteLength,{1}),constant(3,a)},branch(0,{1,{1}},{2,{3}})},
            {{{4,text}},{},ret(4)},{{{5,text}},{},ret(5)}},site};
        auto branches=VerifiedModule::verify({{select}});
        check(branches.function("select").blocks[0].releases.empty(),"either successor keeps a register live");
        rejects("E_LIMIT",[&]{interpret(branches,"select",{Value::boolean(false)},limits);},site);
        limits.blob_live_bytes=6;
        for (bool flag:{true,false})
            check(interpret(branches,"select",{Value::boolean(flag)},limits)==(flag?b:a),"live edge owner survives");
    }
    check(interpret(m,"concat",{a,b})==Value::blob(text,"é😀"),"verified Text concat");
    auto bad=f;bad.parameters[1].type=bytes;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.blocks[0].instructions[0].op=Op::Mul;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Function literal{"literal",{},text,{{{},{constant(0,invalid)},ret(0)}},site};
    rejects("E_MIR",[&]{VerifiedModule::verify({{literal}});},site);
    literal.blocks[0].instructions[0]=constant(0,a);
    auto limits=VerifyLimits{};limits.blob_bytes=1;
    rejects("E_LIMIT",[&]{VerifiedModule::verify({{literal}},limits);},site);
    auto execution=ExecutionLimits{};execution.blob_bytes=5;
    rejects("E_LIMIT",[&]{interpret(m,"concat",{a,b},execution);},site);
    execution.blob_bytes=6;execution.blob_live_bytes=11;
    rejects("E_LIMIT",[&]{interpret(m,"concat",{a,b},execution);},site);
    execution.blob_live_bytes=12;
    ExecutionMetrics metrics;
    check(interpret(m,"concat",{a,b},execution,&metrics)==Value::blob(text,"é😀") &&
        metrics.peak_blob_bytes==12 && metrics.peak_bigint_bytes==0,"independent blob payload budget");
    auto result=Type::decode_result();
    Function join{"join",{{0,text},{1,Type::list(text)}},text,{{{},{op(2,text,Op::JoinList,{0,1})},ret(2)}},site};
    VerifiedModule::verify({{join}});
    auto wrong=join;
    wrong.parameters[1].type=Type::list(bytes);
    rejects("E_MIR",[&]{VerifiedModule::verify({{wrong}});},site);
    wrong=join;
    wrong.result=wrong.blocks[0].instructions[0].result.type=bytes;
    rejects("E_MIR",[&]{VerifiedModule::verify({{wrong}});},site);
    wrong=join;
    wrong.parameters[0].type=u8;
    rejects("E_MIR",[&]{VerifiedModule::verify({{wrong}});},site);
    Function decode{"decode",{{0,bytes}},result,{{{},{op(1,result,Op::DecodeUtf8,{0})},ret(1)}},site};
    auto d=VerifiedModule::verify({{decode}});
    Function encode{"encode",{{0,text}},bytes,{{{},{op(1,bytes,Op::EncodeUtf8,{0})},ret(1)}},site};
    auto e=VerifiedModule::verify({{encode}});
    std::string payload(8192,'x');
    payload+=std::string("\0é",3);
    auto large=Value::blob(text,payload);
    auto copy=large;
    auto raw=interpret(e,"encode",{copy});
    auto decoded=interpret(d,"decode",{raw});
    check(copy.data.data()==large.data.data() && raw.data.data()==large.data.data() &&
          decoded.elements[0].data.data()==large.data.data(),"copy, encode and decode retain immutable storage");
    check(decoded.elements[0]==large && raw.data.scan().scalars==8194,"NUL and UTF-8 scalar count survive copies");
    detail::MIRCharge shared,independent;
    shared.value(large);shared.value(copy);
    independent.value(large);independent.value(Value::blob(text,payload));
    check(independent.total()>=shared.total()+payload.size(),"cache charges each backing allocation once");
    copy.data="changed";
    check(large.data==payload && copy.data=="changed","replacing a handle preserves other snapshots");
    auto malformed=Value::blob(bytes,std::string("ok\xf0\x9f",4));
    auto other=malformed;
    check(malformed.data.scan().error==2 && other.data.scan().missing==2,"shared scan retains malformed suffix");
    rejects("E_VALUE",[&]{Value::blob(text,other.data);});
    auto to_bytes=op(1,bytes,Op::EncodeUtf8,{0});
    auto to_text=op(2,result,Op::DecodeUtf8,{1});
    to_bytes.transferred={0};
    to_text.transferred={0};
    Function roundtrip{"roundtrip",{},result,{{{},{constant(0,large),to_bytes,to_text},ret(2)}},site};
    execution.blob_bytes=execution.blob_live_bytes=payload.size();
    ExecutionMetrics once;
    auto restored=interpret(VerifiedModule::verify({{roundtrip}}),"roundtrip",{},execution,&once);
    check(restored==decoded && restored.elements[0].data.data()==large.data.data() &&
          once.peak_blob_bytes==payload.size(),"UTF-8 round trip keeps a single owner and charge");
    for (auto index:{1u,2u}) {
        wrong=roundtrip;wrong.blocks[0].instructions[index].transferred.clear();
        rejects("E_LIMIT",[&]{interpret(VerifiedModule::verify({{wrong}}),"roundtrip",{},execution);},site);
        wrong=roundtrip;wrong.blocks[0].instructions[index].transferred={1};
        rejects("E_MIR",[&]{VerifiedModule::verify({{wrong}});},site);
        wrong=roundtrip;wrong.blocks[0].instructions.push_back(op(3,Type::natural(64),Op::ByteLength,{index-1}));
        rejects("E_MIR",[&]{VerifiedModule::verify({{wrong}});},site);
    }
    for (auto fn:{encode,decode}) {
        fn.blocks[0].instructions[0].transferred={0};
        rejects("E_MIR",[&]{VerifiedModule::verify({{fn}});},site);
    }
    auto label=Type::distinct("Label",text);
    auto wrap=op(1,label,Op::WrapDistinct,{0});
    auto unwrap=op(2,text,Op::UnwrapDistinct,{1});
    auto created=Type::result(label,Type::construction_error());
    auto checked=op(3,created,Op::TryConstruct,{2});
    wrap.transferred=unwrap.transferred=checked.transferred={0};
    Function labels{"labels",{},created,{{{},{constant(0,large),wrap,unwrap,checked},ret(3)}},site};
    ExecutionMetrics label_metrics;
    auto made=interpret(VerifiedModule::verify({{labels}}),"labels",{},execution,&label_metrics);
    check(made.elements[0]==Value::distinct(label,large) && label_metrics.peak_blob_bytes==payload.size(),
          "distinct round trip and checked constructor keep one payload charge");
    for (auto index:{1u,2u,3u}) {
        wrong=labels;wrong.blocks[0].instructions[index].transferred.clear();
        rejects("E_LIMIT",[&]{interpret(VerifiedModule::verify({{wrong}}),"labels",{},execution);},site);
        wrong=labels;wrong.blocks[0].instructions[index].transferred={1};
        rejects("E_MIR",[&]{VerifiedModule::verify({{wrong}});},site);
        wrong=labels;wrong.blocks[0].instructions.push_back(op(4,Type::natural(64),Op::ByteLength,{index-1}));
        if (index==2) wrong.blocks[0].instructions.back()=op(4,text,Op::UnwrapDistinct,{1});
        rejects("E_MIR",[&]{VerifiedModule::verify({{wrong}});},site);
    }
    Function invalid_decode{"invalid",{},result,{{{},{constant(1,malformed),to_text,constant(3,malformed)},ret(2)}},site};
    execution.blob_live_bytes=4;
    auto failure=interpret(VerifiedModule::verify({{invalid_decode}}),"invalid",{},execution);
    check(failure==interpret(d,"decode",{malformed},execution) &&
          failure.elements[0].elements[0].bits.getZExtValue()==2,"invalid input released after recording byte offset");
    execution.blob_bytes=payload.size();
    execution.blob_live_bytes=2*payload.size()-1;
    rejects("E_LIMIT",[&]{interpret(e,"encode",{large},execution);},site);
    execution.blob_live_bytes++;
    check(interpret(e,"encode",{large},execution,&metrics)==raw &&
          metrics.peak_blob_bytes==2*payload.size(),"shared buffers preserve logical live-byte limits");
    execution.blob_live_bytes=1;
    check(!interpret(d,"decode",{Value::blob(bytes,"\xff")},execution).bits.isZero(),"failed decode retains no output blob");
    rejects("E_LIMIT",[&]{interpret(d,"decode",{Value::blob(bytes,"a")},execution);},site);
}

void sequence_verification() {
    auto c=Type::character(),t=Type::text();
    for (auto kind:{Op::EqIgnoreAsciiCase,Op::Equal,Op::NotEqual}) {
        auto compare=op(1,Type::boolean(),kind,{0});
        compare.literal=Value::blob(t,"HoST");
        Function f{"compare",{{0,t}},Type::boolean(),{{{},{compare},ret(1)}},site};
        auto module=VerifiedModule::verify({{f}});
        check(interpret(module,"compare",{Value::blob(t,"host")})==Value::boolean(kind!=Op::Equal),"literal case sensitivity");
        check(interpret(module,"compare",{Value::blob(t,"HoST")})==Value::boolean(kind!=Op::NotEqual),"literal exact match");
        auto limits=VerifyLimits{};
        limits.blob_bytes=3;
        rejects("E_LIMIT",[&]{VerifiedModule::verify({{f}},limits);},site);
        auto& inst=f.blocks[0].instructions[0];
        inst.operands={0,0};
        rejects("E_MIR",[&]{VerifiedModule::verify({{f}});},site);
        inst.operands={0};
        inst.literal=Value::blob(Type::bytes(),"Host");
        rejects("E_MIR",[&]{VerifiedModule::verify({{f}});},site);
        inst.literal.reset();
        rejects("E_MIR",[&]{VerifiedModule::verify({{f}});},site);
    }
    for (auto search:{Op::FindBytes,Op::RFindBytes}) {
        auto offset=Type::natural(64),result=Type::option(offset);
        Function find{"find",{{0,t},{1,t},{2,offset}},result,
                      {{{},{op(3,result,search,{0,1,2})},ret(3)}},site};
        for (auto type:{t,Type::bytes()}) {
            find.parameters[0].type=find.parameters[1].type=type;
            auto module=VerifiedModule::verify({{find}});
            auto hit=interpret(module,"find",{Value::blob(type,"猫"),Value::blob(type,""),number(offset,1)});
            check(hit.bits.isZero()==type.is_text(),"only Text rejects a bound inside a scalar");
            auto fixed=find;
            auto& search_inst=fixed.blocks[0].instructions[0];
            search_inst.operands={0,2};
            search_inst.literal=Value::blob(type,"");
            auto compiled=VerifiedModule::verify({{fixed}});
            check(interpret(compiled,"find",{Value::blob(type,"猫"),Value::blob(type,"unused"),number(offset,1)})==hit,
                  "constant pattern respects the receiver's byte boundaries");
            search_inst.literal=Value::blob(type.is_text()?Type::bytes():t,"");
            rejects("E_MIR",[&]{VerifiedModule::verify({{fixed}});},site);
            auto mixed=find;
            mixed.parameters[1].type=type.is_text()?Type::bytes():t;
            rejects("E_MIR",[&]{VerifiedModule::verify({{mixed}});},site);
        }
        find.parameters[0].type=find.parameters[1].type=t;
        find.blocks[0].instructions[0].op=Op::FindAnyByte;
        rejects("E_MIR",[&]{VerifiedModule::verify({{find}});},site);
    }
    for (auto search:{Op::FindAnyByte,Op::SkipAnyByte}) {
        auto bytes=Type::bytes(),offset=Type::natural(64);
        auto result=search==Op::SkipAnyByte?offset:Type::option(offset);
        auto scan=op(2,result,search,{0,1});
        std::string table(256,0);
        table[255]=1;
        scan.literal=Value::blob(bytes,table);
        Function f{"scan",{{0,bytes},{1,offset}},result,{{{},{scan},ret(2)}},site};
        auto module=VerifiedModule::verify({{f}});
        auto hit=interpret(module,"scan",{Value::blob(bytes,"x\xff!"),number(offset,1)});
        check(search==Op::SkipAnyByte?hit==number(offset,2):hit==Value::variant(result,1,{number(offset,1)}),
              "static membership table handles high bytes");
        for (auto invalid:{Value::blob(bytes,table.substr(1)),Value::blob(bytes,table+"x"),
                          Value::blob(bytes,std::string(256,2)),Value::blob(t,std::string(256,0))}) {
            auto bad=f;
            bad.blocks[0].instructions[0].literal=invalid;
            rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
        }
        auto bad=f;
        bad.blocks[0].instructions[0].operands={0,0};
        rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    }
    check(Value::character(0x10ffff).well_formed() && Value::character(0).well_formed(),"Char boundary");
    for (unsigned n:{0xd800u,0xdfffu,0x110000u,0x200000u})
        rejects("E_VALUE",[&]{Value::character(n);});
    check(!Value{c,llvm::APInt(21,0xd800)}.well_formed(),"surrogate not a Char");
    check(!Value{c,llvm::APInt(32,97)}.well_formed(),"Char representation width checked");
    Function f{"slice",{{0,t},{1,u8}},t,{{{},{op(2,t,Op::Slice,{0,1})},ret(2)}},site};
    f.blocks[0].instructions[0].index=1;
    auto m=VerifiedModule::verify({{f}});
    check(interpret(m,"slice",{Value::blob(t,"aé"),number(u8,1)}).data=="é","verified slice");
    for (unsigned mask:{0u,3u,7u,8u}) {
        auto bad=f;bad.blocks[0].instructions[0].index=mask;
        rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    }
    auto bad=f;bad.blocks[0].instructions[0].index.reset();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.parameters[1].type=bool_t;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.blocks[0].instructions[0].op=Op::TrySlice;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Function index{"index",{{0,t},{1,u8}},c,{{{},{op(2,c,Op::Index,{0,1})},ret(2)}},site};
    auto indexed=VerifiedModule::verify({{index}});
    check(interpret(indexed,"index",{Value::blob(t,"é"),number(u8,0)})==Value::character(233),"verified scalar index");
    bad=index;bad.parameters[0].type=Type::bytes();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=index;bad.blocks[0].instructions[0].op=Op::GetIndex;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Function encode{"encode",{{0,c}},t,{{{},{op(1,t,Op::CharText,{0})},ret(1)}},site};
    auto choice=Type::sum("Choice",{"Empty","Value"},{{},{"data"}},{{},{u8}});
    Function tag{"tag",{{0,choice}},t,{{{},{op(1,t,Op::VariantText,{0})},ret(1)}},site};
    auto tags=VerifiedModule::verify({{tag}});
    auto active=Value::variant(choice,1,{number(u8,42)});
    check(interpret(tags,"tag",{active}).data=="Value","enum interpolation omits payload");
    ExecutionLimits small;small.blob_bytes=4;
    rejects("E_LIMIT",[&]{interpret(tags,"tag",{active},small);},site);
    bad=tag;bad.parameters[0].type=c;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=tag;bad.parameters[0].type.fields[1]="\xff";
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto converter=VerifiedModule::verify({{encode}});
    ExecutionLimits limits;limits.blob_bytes=3;
    rejects("E_LIMIT",[&]{interpret(converter,"encode",{Value::character(0x1f600)},limits);},site);
    limits.blob_bytes=4;limits.blob_live_bytes=3;
    rejects("E_LIMIT",[&]{interpret(converter,"encode",{Value::character(0x1f600)},limits);},site);
    limits.blob_live_bytes=4;ExecutionMetrics metrics;
    check(interpret(converter,"encode",{Value::character(0x1f600)},limits,&metrics).data=="😀" &&
        metrics.peak_blob_bytes==4 && metrics.peak_bigint_bytes==0,"Char output independent budget");
}

void array_verification() {
    auto type=Type::array(u8,3);
    auto empty=Type::array(Type::big_integer(),0);
    check(type.well_formed() && type.elements.size()==1 && type.storage_count()==3 &&
        type.storage_element(2)==u8 && type.str()=="Array[UInt[8], 3]","compact typed array representation");
    check(empty.well_formed() && !empty.bigint_leaves() && !empty.variable_encoding(),"zero extent has no dynamic storage");
    check(Type::array(Type::array(Type::text(),2),3).blob_leaves()==6,"nested extent resource inventory");
    auto matrix=Type::array(Type::array(u8,64),64);
    check(matrix.well_formed() && matrix.indirect_array() && matrix.list_leaves()==1 &&
          !matrix.variable_encoding(),"matrix uses one handle and fixed wire layout");
    auto page=Type::array(u8,4096);
    auto packed=Value::array(page,std::vector<Value>(4096,number(u8,7)));
    auto copy=packed;
    check(packed.well_formed() && packed.items().size()==4096 && packed.resources().wire_bytes==4096 &&
          copy.list_storage && copy.list_storage==packed.list_storage && copy.items().back()==number(u8,7),
          "array shares backing without a wire count");
    copy.type.extent++;
    check(!copy.well_formed(),"array extent must match backing");
    rejects("E_VALUE",[&]{Value::array(page,{number(u8,7)});});
    check(Type::array(u8,UINT32_MAX).well_formed(),"the declared length does not allocate storage");
    auto malformed=type;malformed.elements.push_back(u8);
    check(!malformed.well_formed(),"array has exactly one element type");
    malformed=type;malformed.bits=8;
    check(!malformed.well_formed(),"array cannot have integer width");
    malformed=u8;malformed.extent=1;
    check(!malformed.well_formed(),"extent cannot appear on scalar");
    auto array=Value::array(type,{number(u8,1),number(u8,2),number(u8,3)});
    check(array.well_formed(),"homogeneous value");
    rejects("E_VALUE",[&]{Value::array(type,{number(u8,1)});});
    rejects("E_VALUE",[&]{Value::array(type,{number(u8,1),number(i8,2),number(u8,3)});});
    rejects("E_VALUE",[&]{Value::product(type,array.elements);});
    Function f{"index",{{0,type},{1,u8}},u8,{{{},{op(2,u8,Op::Index,{0,1})},ret(2)}},site};
    auto m=VerifiedModule::verify({{f}});
    for (unsigned i=0;i<3;++i) check(interpret(m,"index",{array,number(u8,i)})==array.elements[i],"verified array index");
    rejects("E_INDEX",[&]{interpret(m,"index",{array,number(u8,3)});},site);
    auto bad=f;bad.parameters[1].type=bool_t;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.blocks[0].instructions[0].op=Op::GetIndex;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Function make{"make",{{0,u8},{1,u8},{2,u8}},type,{{{},{op(3,type,Op::Array,{0,1,2})},ret(3)}},site};
    Function read{"read",{{0,Type::bytes()}},Type::option(u8),{{{},{op(1,Type::option(u8),Op::ReadLE,{0})},ret(1)}},site};
    VerifiedModule::verify({{read}});
    bad=read;bad.parameters.push_back({2,Type::natural(64)});
    bad.blocks[0].instructions[0].operands.push_back(2);
    VerifiedModule::verify({{bad}});
    bad.parameters.back().type=Type::integer(64);
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad.blocks[0].instructions[0].operands.push_back(2);
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=read;bad.parameters[0].type=Type::text();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=read;bad.blocks[0].instructions[0].result.type=bad.result=Type::option(Type::big_integer());
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=read;bad.blocks[0].instructions[0].op=Op::WriteBE;
    bad.blocks[0].instructions[0].result.type=bad.result=Type::bytes();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Function unpack{"unpack",{{0,Type::bytes()}},type,{{{},{op(1,type,Op::BytesToArray,{0})},ret(1)}},site};
    Function pack{"pack",{{0,type}},Type::bytes(),{{{},{op(1,Type::bytes(),Op::ArrayToBytes,{0})},ret(1)}},site};
    auto binary=VerifiedModule::verify({{unpack,pack}});
    auto bytes=Value::blob(Type::bytes(),"\x01\x02\x03");
    check(interpret(binary,"unpack",{bytes})==array && interpret(binary,"pack",{array})==bytes,"array byte order");
    rejects("E_INDEX",[&]{interpret(binary,"unpack",{Value::blob(Type::bytes(),"ab")});},site);
    bad=unpack;bad.parameters[0].type=Type::text();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=pack;bad.parameters[0].type=Type::array(i8,3);
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto list=Type::list(u8);
    Function convert{"fixed",{{0,list}},type,{{{},{op(1,type,Op::ListToArray,{0})},ret(1)}},site};
    auto fixed=VerifiedModule::verify({{convert}});
    check(interpret(fixed,"fixed",{Value::list(list,array.elements)})==array,"checked list to array");
    rejects("E_INDEX",[&]{interpret(fixed,"fixed",{Value::list(list,{})});},site);
    bad=convert;bad.parameters[0].type=Type::list(i8);
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=convert;bad.parameters[0].type=type;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=convert;bad.blocks[0].instructions[0].operands.clear();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto constructed=VerifiedModule::verify({{make}});
    check(interpret(constructed,"make",array.elements)==array,"verified array constructor");
    bad=make;bad.blocks[0].instructions[0].operands.pop_back();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=make;bad.parameters[2].type=i8;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto mixed=Type::array(Type::text(),2);
    auto result=Type::option(Type::text());
    Function get{"get",{{0,mixed},{1,u8}},result,{{{},{op(2,result,Op::GetIndex,{0,1})},ret(2)}},site};
    auto checked=VerifiedModule::verify({{get}});
    auto input=Value::array(mixed,{Value::blob(Type::text(),"é"),Value::blob(Type::text(),"a")});
    ExecutionLimits limits;limits.blob_live_bytes=3;
    check(interpret(checked,"get",{input,number(u8,3)},limits).bits.isZero(),"None retains no selected blob");
    rejects("E_LIMIT",[&]{interpret(checked,"get",{input,number(u8,0)},limits);},site);
    limits.blob_live_bytes=5;ExecutionMetrics metrics;
    check(interpret(checked,"get",{input,number(u8,0)},limits,&metrics).elements[0]==input.elements[0] &&
        metrics.peak_blob_bytes==5,"selected element copy has exact charge");
}

void view_indices() {
    auto u64=Type::natural(64);
    Function f{"offset",{{0,u64},{1,u64},{2,i8}},u64,
        {{{},{op(3,u64,Op::ViewIndex,{0,1,2})},ret(3)}},site};
    auto m=VerifiedModule::verify({{f}});
    auto index=[&](uint64_t start,uint64_t size,unsigned position) {
        return interpret(m,"offset",{number(u64,start),number(u64,size),number(i8,position)});
    };
    check(index(5,2,1)==number(u64,6),"relative view index");
    auto invalid=number(u64,UINT64_MAX);
    check(index(5,2,2)==invalid && index(5,2,255)==invalid && index(5,0,0)==invalid,
          "out of range view index cannot access adjacent elements");
    check(index(UINT64_MAX,2,1)==invalid,"malformed view offset cannot wrap");
    for (unsigned i=0;i<3;++i) {
        auto bad=f;bad.parameters[i].type=bool_t;
        rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    }
    auto bad=f;bad.blocks[0].instructions[0].operands.pop_back();
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
}

void indexed_assignment_verification() {
    auto arr=Type::array(u8,2);
    auto value=Value::array(arr,{number(u8,10),number(u8,20)});
    Function check_index{"check_index",{{0,arr},{1,i8}},Type::natural(64),
        {{{},{op(2,Type::natural(64),Op::CheckIndex,{0,1})},ret(2)}},site};
    auto checked=VerifiedModule::verify({{check_index}});
    check(interpret(checked,"check_index",{value,number(i8,1)}).str()=="1","checked writable index normalization");
    rejects("E_INDEX",[&]{interpret(checked,"check_index",{value,number(i8,255)});},site);
    auto bad=check_index;bad.parameters[1].type=bool_t;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=check_index;bad.result=u8;bad.blocks[0].instructions[0].result.type=u8;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    Function replace{"replace",{{0,arr},{1,i8},{2,u8}},arr,
        {{{},{op(3,arr,Op::ReplaceIndex,{0,1,2})},ret(3)}},site};
    auto updated=VerifiedModule::verify({{replace}});
    check(interpret(updated,"replace",{value,number(i8,0),number(u8,42)}).elements[0]==number(u8,42),
        "independent verified replacement");
    rejects("E_INDEX",[&]{interpret(updated,"replace",{value,number(i8,2),number(u8,42)});},site);
    bad=replace;bad.parameters[2].type=i8;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=replace;bad.result=Type::array(u8,3);bad.blocks[0].instructions[0].result.type=bad.result;
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto empty=Type::array(u8,0);
    auto zero=replace;zero.parameters[0].type=empty;zero.result=empty;zero.blocks[0].instructions[0].result.type=empty;
    auto invalid=VerifiedModule::verify({{zero}});
    rejects("E_INDEX",[&]{interpret(invalid,"replace",{Value::array(empty,{}),number(i8,0),number(u8,42)});},site);
}

void stream_verification() {
    auto item=Type::option(Type::result(Type::bytes(),Type::file_error()));
    auto begin=op(3,Type::unit(),Op::StreamBegin,{0,1});
    auto next=op(4,item,Op::StreamNext,{});
    auto end=op(5,Type::unit(),Op::StreamEnd,{});
    Function f{"stream",{{0,Type::text()},{1,Type::natural(64)},{2,bool_t}},Type::unit(),
               {{{},{begin,next,end},ret(5)}},site};
    auto m=VerifiedModule::verify({{f}});
    check(m.function("stream").inferred_effects & effect_io,"file stream requires io");
    auto automatic=f;
    auto& open=automatic.blocks[0].instructions[0];
    open.operands={0};
    VerifiedModule::verify({{automatic}});
    open.operands={};
    rejects("E_MIR",[&]{VerifiedModule::verify({{automatic}});},site);
    open.op=Op::StdinBegin;
    VerifiedModule::verify({{automatic}});
    open.operands={2};
    rejects("E_MIR",[&]{VerifiedModule::verify({{automatic}});},site);
    open.operands={1,1};
    rejects("E_MIR",[&]{VerifiedModule::verify({{automatic}});},site);
    auto bad=f;
    auto text=op(6,Type::option(Type::result(Type::text(),Type::file_error())),Op::StreamNext,{});
    auto inner=op(7,Type::unit(),Op::StreamBegin,{0,1});
    auto close=op(8,Type::unit(),Op::StreamEnd,{});
    auto binding=op(9,Type::reader(true),Op::StreamBind,{});
    binding.index=0;
    auto read=op(10,item,Op::ReaderNext,{9});
    auto transfer=binding;
    transfer.result.id=11;
    transfer.index=SYNTREL_HANDOFF_BYTES;
    auto factory=f;
    factory.name="open";
    factory.result=Type::reader(true);
    factory.blocks[0].instructions={begin,binding,transfer};
    factory.blocks[0].exit=ret(11);
    auto opened=op(12,Type::reader(true),Op::Call,{0,1,2});
    opened.callee="open";
    auto caller=f;
    caller.blocks[0].instructions={opened,end};
    auto owned=VerifiedModule::verify({{factory,caller}});
    check(owned.function("stream").inferred_effects & effect_io,"reader handoff requires io");
    rejects("E_ABI",[&]{check_entry_identity(owned.function("open"));},site);
    auto broken=factory;
    broken.blocks[0].exit=ret(9);
    rejects("E_MIR",[&]{VerifiedModule::verify({{broken}});},site);
    broken=factory;broken.blocks[0].instructions={begin,transfer};
    rejects("E_MIR",[&]{VerifiedModule::verify({{broken}});},site);
    broken.blocks[0].instructions={begin,inner,binding,transfer};
    rejects("E_MIR",[&]{VerifiedModule::verify({{broken}});},site);
    auto parent_close=op(13,Type::unit(),Op::StreamEndParent,{});
    auto nested=factory;
    nested.blocks[0].instructions={begin,inner,binding,parent_close,transfer};
    check(VerifiedModule::verify({{nested}}).function("open").declared_result().is_reader(),
        "retain bound inner reader while closing a local parent");
    broken.blocks[0].instructions={begin,binding,parent_close,transfer};
    rejects("E_MIR",[&]{VerifiedModule::verify({{broken}});},site);
    broken.blocks[0].instructions={begin,binding,inner,parent_close,transfer};
    rejects("E_MIR",[&]{VerifiedModule::verify({{broken}});},site);
    broken.blocks[0].instructions={begin,inner,binding,parent_close,op(14,Type::unit(),Op::StreamEndParent,{}),transfer};
    rejects("E_MIR",[&]{VerifiedModule::verify({{broken}});},site);
    broken.blocks[0].instructions={begin,binding,end,transfer};
    rejects("E_MIR",[&]{VerifiedModule::verify({{broken}});},site);
    caller.blocks[0].instructions={opened,constant(5,Value::unit())};
    rejects("E_MIR",[&]{VerifiedModule::verify({{factory,caller}});},site);
    auto maybe=factory;
    maybe.result=Type::option(factory.result);
    auto some=op(14,maybe.result,Op::MakeVariant,{11});some.index=1;
    auto none=op(14,maybe.result,Op::MakeVariant,{});none.index=0;
    maybe.blocks[0].instructions={begin,binding,transfer,some};
    maybe.blocks[0].exit=ret(14);
    auto attempt=opened;attempt.result.type=maybe.result;
    auto present=op(15,bool_t,Op::IsVariant,{12});present.index=1;
    auto consume=f;
    consume.blocks={{{},{attempt,present},{ExitKind::Branch,15,{{1,{}},{2,{}}},site}},
                    {{},{end},ret(5)},{{},{constant(16,Value::unit())},ret(16)}};
    check(VerifiedModule::verify({{maybe,consume}}).function("stream").inferred_effects & effect_io,
          "only Some creates a stream in the caller");
    auto invalid=consume;
    invalid.blocks[0].exit.value=2;
    rejects("E_MIR",[&]{VerifiedModule::verify({{maybe,invalid}});},site);
    invalid=consume;invalid.blocks[0].instructions.back().index=0;
    rejects("E_MIR",[&]{VerifiedModule::verify({{maybe,invalid}});},site);
    invalid=consume;invalid.blocks[1].instructions={constant(5,Value::unit())};
    rejects("E_MIR",[&]{VerifiedModule::verify({{maybe,invalid}});},site);
    maybe.blocks[0].instructions={begin,binding,none};
    rejects("E_MIR",[&]{VerifiedModule::verify({{maybe}});},site);
    some.operands={9};
    maybe.blocks[0].instructions={begin,binding,some};
    rejects("E_MIR",[&]{VerifiedModule::verify({{maybe}});},site);
    maybe.blocks[0].instructions={begin,binding,end,none};
    check(VerifiedModule::verify({{maybe,consume}}).function("open").declared_result().is_reader_wrapper(),
          "None after cleanup returns no stream");
    bad.blocks[0].instructions={begin,binding,read,end};
    check(VerifiedModule::verify({{bad}}).function("stream").inferred_effects & effect_io,"bound reader requires io");
    bad.blocks[0].instructions={binding,read,end};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad.blocks[0].instructions={begin,binding,text,end};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad.blocks[0].instructions={begin,op(9,Type::reader(true),Op::WrapDistinct,{1}),read,end};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    auto outer=next;
    outer.index=1;
    bad.blocks[0].instructions={begin,inner,text,outer,close,end};
    check(VerifiedModule::verify({{bad}}).function("stream").inferred_effects & effect_io,"nested reader selection");
    bad.blocks[0].instructions={begin,outer,end};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad.blocks[0].instructions={begin,text,inner,outer,close,end};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad.blocks[0].instructions={begin,next,text,end};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad.blocks[0].instructions={begin,text,end};
    check(VerifiedModule::verify({{bad}}).function("stream").inferred_effects & effect_io,"text reader requires io");
    bad.blocks[0].instructions={next,end};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.blocks[0].instructions={begin,next};bad.blocks[0].exit=ret(3);
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.blocks[0].instructions={begin,end,next};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
    bad=f;bad.blocks={{{},{},branch(2,{1,{}},{2,{}})},{{},{begin},jump(3,{})},
                      {{},{op(6,Type::unit(),Op::StreamBegin,{0,1})},jump(3,{})},{{},{next,end},ret(5)}};
    rejects("E_MIR",[&]{VerifiedModule::verify({{bad}});},site);
}

void transfer_verification() {
    auto list=Type::list(u8);
    {
        auto join=op(2,list,Op::List,{0,1});
        join.index=3;
        Function mixed{"mixed",{{0,list},{1,u8}},list,{{{},{join},ret(2)}},site};
        auto module=VerifiedModule::verify({{mixed}});
        const auto one=number(u8,1),two=number(u8,2);
        check(interpret(module,"mixed",{Value::list(list,{one,two}),one})==Value::list(list,{one,two,one}),
              "mixed list expands in operand order");
        for (auto n:{1u,3u})
            rejects("E_INTERNAL",[&]{interpret(module,"mixed",{Value::list(list,std::vector<Value>(n,one)),two});},site);
        VerifyLimits limits;
        limits.list_elements=2;
        rejects("E_LIMIT",[&]{VerifiedModule::verify({{mixed}},limits);},site);
        auto invalid=mixed;
        invalid.blocks[0].instructions[0].index.reset();
        rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
        invalid=mixed;
        invalid.parameters[0].type=u8;
        rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
        invalid=mixed;
        invalid.blocks[0].instructions[0].index=2;
        rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
    }
    auto append=op(3,list,Op::ListAppend,{1,2});
    append.transferred={0};
    Function grow{"grow",{},list,{{{},{op(0,list,Op::List,{})},jump(1,{0})},
        {{{1,list}},{constant(2,number(u8,5)),append},ret(3)}},site};
    {
        const auto result=Type::tuple({u8,list});
        auto cow=append;
        cow.op=Op::ListAppendCow;
        Function push{"push",{{0,list}},result,{{{},{},jump(1,{0})},
            {{{1,list}},{constant(2,number(u8,5)),cow,op(4,result,Op::Tuple,{2,3})},ret(4)}},site};
        push.inout_parameters={true};
        auto verified=VerifiedModule::verify({{push}});
        auto original=Value::list(list,{number(u8,1)});
        auto once=interpret(verified,"push",{original}).elements[1];
        ExecutionMetrics metrics;
        auto twice=interpret(verified,"push",{once},{},&metrics);
        check(original.items().size()==1 && once.items().size()==2 && twice.elements[1].items().size()==3 &&
              metrics.list_work_bytes==list_base_charge(u8,3),"re-entered list pays for detaching from host storage");
        auto invalid=push;
        invalid.borrowed_parameters={true};
        rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
        invalid=push;invalid.take_parameters={true};
        rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
        invalid=push;invalid.blocks[1].instructions.back().operands[1]=0;
        rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
        invalid=push;invalid.blocks[1].exit=jump(0,{});
        rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
        auto call=op(1,result,Op::Call,{0},"push");call.transferred={0};
        Function invoke{"invoke",{},result,{{{},{op(0,list,Op::List,{}),call},ret(1)}},site};
        check(interpret(VerifiedModule::verify({{push,invoke}}),"invoke",{}).elements[1].items().size()==1,
              "last local list can transfer to inout");
        invoke.blocks[0].instructions.push_back(op(2,Type::natural(64),Op::ListLength,{0}));
        rejects("E_MIR",[&]{VerifiedModule::verify({{push,invoke}});},site);
    }
    auto self=op(1,list,Op::Add,{0,0});self.transferred={0};
    Function duplicate_list{"duplicate_list",{},list,{{{},{op(0,list,Op::List,{}),self},ret(1)}},site};
    rejects("E_MIR",[&]{VerifiedModule::verify({{duplicate_list}});},site);
    auto scalar=binary("scalar",u8,Op::Add);
    scalar.blocks[0].instructions.back().transferred={0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{scalar}});},site);
    auto grown=VerifiedModule::verify({{grow}});
    check(interpret(grown,"grow",{}).items()[0]==number(u8,5),"verified exclusive append");
    auto invalid=grow;
    invalid.blocks[1].exit=ret(1);
    rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
    invalid=grow;invalid.blocks[1].instructions.back().transferred={1};
    rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
    invalid=grow;invalid.blocks[0].instructions.front()=constant(0,Value::list(list,{}));
    rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
    invalid=grow;invalid.blocks[0].exit=jump(1,{0,0});
    invalid.blocks[1].parameters.push_back({4,list});
    rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
    auto dynamic=invalid;
    dynamic.blocks[1].instructions.back().op=Op::ListAppendCow;
    auto detached=VerifiedModule::verify({{dynamic}});
    check(interpret(detached,"grow",{}).items()[0]==number(u8,5),"dynamic append accepts aliased input");
    invalid=dynamic;invalid.blocks[1].instructions.back().transferred.clear();
    rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
    invalid=dynamic;invalid.blocks[1].exit=ret(1);
    rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
    auto literal=dynamic;
    literal.blocks[0].instructions.front()=constant(0,Value::list(list,{}));
    auto repeated=VerifiedModule::verify({{literal}});
    for (int i=0;i<2;++i) check(interpret(repeated,"grow",{}).items().size()==1,"constant storage is never mutated");
    invalid=grow;
    invalid.blocks[0].instructions.push_back(op(4,Type::list(list),Op::List,{0}));
    rejects("E_MIR",[&]{VerifiedModule::verify({{invalid}});},site);
    auto text=Type::text(),len=Type::natural(64);
    Function sink{"sink",{{0,text}},len,{{{},{op(1,len,Op::ByteLength,{0})},ret(1)}},site};
    sink.take_parameters={true};
    auto invoke=op(2,len,Op::Call,{1},"sink");invoke.transferred={0};
    Function caller{"caller",{},len,{{{},{constant(0,Value::blob(text,"abc"))},jump(1,{0})},
        {{{1,text}},{invoke},ret(2)}},site};
    auto m=VerifiedModule::verify({{sink,caller}});
    ExecutionLimits budget;budget.blob_live_bytes=3;
    ExecutionMetrics usage;
    check(interpret(m,"caller",{},budget,&usage).str()=="3" && usage.peak_blob_bytes==3,
        "owned block parameter transfers without duplicate charge");
    auto bad=caller;
    bad.blocks[1].instructions.push_back(op(3,len,Op::ByteLength,{1}));bad.blocks[1].exit=ret(3);
    rejects("E_MIR",[&]{VerifiedModule::verify({{sink,bad}});},site);
    bad=caller;bad.blocks[1].exit=jump(2,{1});bad.blocks.push_back({{{3,text}},{op(4,len,Op::ByteLength,{3})},ret(4)});
    rejects("E_MIR",[&]{VerifiedModule::verify({{sink,bad}});},site);
    bad=caller;bad.blocks[1].instructions[0].transferred={0,0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{sink,bad}});},site);
    bad=caller;bad.blocks[1].instructions[0].transferred={1};
    rejects("E_MIR",[&]{VerifiedModule::verify({{sink,bad}});},site);
    bad=caller;bad.blocks[0].instructions[0].transferred={0};
    rejects("E_MIR",[&]{VerifiedModule::verify({{sink,bad}});},site);
    auto ordinary=sink;ordinary.take_parameters.clear();
    auto moved_value=VerifiedModule::verify({{ordinary,caller}});
    {
        auto ft=Type::callable({text},len,{},0);
        auto ref=op(0,ft,Op::FunctionRef,{},"sink");
        auto call=op(2,len,Op::CallIndirect,{0,1});
        call.transferred={1};
        Function indirect{"indirect",{},len,{{{},{ref,constant(1,Value::blob(text,"abc")),call},ret(2)}},site};
        auto vm=VerifiedModule::verify({{ordinary,indirect}});
        check(interpret(vm,"indirect",{},budget).str()=="3","indirect call transfers visible input");
        for (auto positions:{std::vector<std::uint32_t>{0},{2},{1,1}}) {
            auto invalid=indirect;
            invalid.blocks[0].instructions[2].transferred=positions;
            rejects("E_MIR",[&]{VerifiedModule::verify({{ordinary,invalid}});},site);
        }
        indirect.blocks[0].instructions.push_back(op(3,len,Op::ByteLength,{1}));
        rejects("E_MIR",[&]{VerifiedModule::verify({{ordinary,indirect}});},site);
    }
    check(interpret(moved_value,"caller",{},budget).str()=="3","ordinary parameter can receive a dead owner");
    auto borrowed=ordinary;borrowed.borrowed_parameters={true};
    rejects("E_MIR",[&]{VerifiedModule::verify({{borrowed,caller}});},site);
    auto loan=sink;loan.borrowed_parameters={true};
    rejects("E_MIR",[&]{VerifiedModule::verify({{loan,caller}});},site);
    auto global=caller;global.parameters={{0,text}};
    global.blocks={{{},{op(1,len,Op::Call,{0},"sink")},ret(1)}};
    global.blocks[0].instructions[0].transferred={0};
    auto terminal=VerifiedModule::verify({{sink,global}});
    check(interpret(terminal,"caller",{Value::blob(text,"abc")},budget).str()=="3",
        "terminal owned parameter transfer is valid");
    auto global_loan=global;global_loan.borrowed_parameters={true};
    rejects("E_MIR",[&]{VerifiedModule::verify({{sink,global_loan}});},site);
    auto global_later=global;global_later.blocks[0].exit=jump(1,{1});
    global_later.blocks.push_back({{{2,len}},{},ret(2)});
    rejects("E_MIR",[&]{VerifiedModule::verify({{sink,global_later}});},site);
    auto global_reuse=global;global_reuse.blocks[0].instructions.push_back(op(2,len,Op::ByteLength,{0}));
    global_reuse.blocks[0].exit=ret(2);
    rejects("E_MIR",[&]{VerifiedModule::verify({{sink,global_reuse}});},site);
    auto twice=sink;twice.parameters.push_back({2,text});twice.take_parameters={true,false};
    bad=caller;bad.blocks[1].instructions[0].operands={1,1};
    rejects("E_MIR",[&]{VerifiedModule::verify({{twice,bad}});},site);
}

}
int main() {
    try {
        numeric(); array_congruences(); signed_guard_ranges(); native_guard_joins(); array_bound_joins(); control(); invalid(); aggregate_verification(); named_product_verification(); sum_verification(); contract_verification(); refinement_verification(); checked_conversion_verification(); checked_construction_verification(); blob_verification(); shared_capture_release(); sequence_verification(); array_verification(); view_indices(); indexed_assignment_verification(); transfer_verification(); stream_verification();
        std::cout << "Core: " << checks << " checks, 0 failures\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAILED: " << e.what() << '\n';
        return 1;
    }
}
