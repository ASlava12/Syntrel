#include "lang/hir.hpp"
#include "lang/interpreter.hpp"

#include <functional>
#include <iostream>

using namespace lang;
using namespace lang::hir;
namespace {
const Type I = Type::integer(16);
const Type B = Type::boolean();
const Span site{"hir.lang", 5, 15};
const Span left_site{"hir.lang", 20, 25};
const Span right_site{"hir.lang", 30, 35};
std::size_t checks{};
void check(bool cond, std::string_view message) {
    ++checks;
    if (!cond) throw std::runtime_error(std::string(message));
}
void reject(std::string_view code, const std::function<void()>& f, const Span& span = site) {
    ++checks;
    try { f(); }
    catch (const Diagnostic& d) {
        if (d.code == code && d.span == span) return;
        throw std::runtime_error("unexpected diagnostic: " + d.code + ": " + d.what());
    }
    throw std::runtime_error("missing diagnostic: " + std::string(code));
}
Value num(int n, Type type = I) {
    return Value::integer(type,llvm::APInt(type.bits,static_cast<std::uint64_t>(n),false,true));
}
Expr literal(Value v, Span s=site) { return {ExprKind::Literal,{}, {},std::move(v),std::move(s)}; }
Expr integer(int n) { return literal(num(n)); }
Expr boolean(bool value) { return literal(Value::boolean(value)); }
Expr name(std::string n, Span s=site) { return {ExprKind::Name,{},std::move(n),{},std::move(s)}; }
Expr apply(ExprKind kind, std::vector<Expr> args, Span s=site) {
    return {kind,std::move(args),{},{},std::move(s)};
}
Expr call(std::string n, std::vector<Expr> args, Span s=site) {
    return {ExprKind::Call,std::move(args),std::move(n),{},std::move(s)};
}
Expr add(Expr a, Expr b) { return apply(ExprKind::Add,{std::move(a),std::move(b)}); }
Expr sub(Expr a, Expr b) { return apply(ExprKind::Sub,{std::move(a),std::move(b)}); }
Expr mul(Expr a, Expr b) { return apply(ExprKind::Mul,{std::move(a),std::move(b)}); }
Expr less(Expr a, Expr b) { return apply(ExprKind::Less,{std::move(a),std::move(b)}); }
Expr eq(Expr a, Expr b) { return apply(ExprKind::Equal,{std::move(a),std::move(b)}); }
Stmt bind(std::string n, Expr value, bool mut=false, std::optional<Type> type={}) {
    return {mut?StmtKind::Var:StmtKind::Val,std::move(n),type,{std::move(value)},{},{},site};
}
Stmt assign(std::string n, Expr value, StmtKind k=StmtKind::Assign) {
    return {k,std::move(n),{},{std::move(value)},{},{},site};
}
Stmt ret(Expr value) { return {StmtKind::Return,{},{},{std::move(value)},{},{},site}; }
Stmt control(StmtKind kind) { return {kind,{},{},{},{},{},site}; }
Stmt scoped(std::vector<Stmt> body) { return {StmtKind::Scope,{},{},{},std::move(body),{},site}; }
Stmt conditional(Expr test, std::vector<Stmt> yes, std::vector<Stmt> no={}) {
    return {StmtKind::If,{},{},{std::move(test)},std::move(yes),std::move(no),site};
}
Stmt loop(Expr test, std::vector<Stmt> body) {
    return {StmtKind::While,{},{},{std::move(test)},std::move(body),{},site};
}
Definition function(std::string n, Type result, std::vector<Stmt> body, std::vector<Parameter> params={}) {
    return {std::move(n),std::move(params),result,std::move(body),site};
}
Value eval(std::vector<Definition> defs, std::vector<Value> args={}) {
    return interpret(compile(defs),"main",args);
}
Expr overflow(Span s) {
    return apply(ExprKind::Add,{integer(32767),integer(1)},std::move(s));
}
void scopes() {
    auto main = function("main",I,{
        bind("total",integer(7),true),
        scoped({
            bind("total",add(name("total"),integer(5))),
            scoped({bind("total",add(name("total"),integer(1)))}),
            bind("other",name("total")),
        }),
        ret(name("total"))
    });
    auto signatures=collect_signatures({main});
    auto resolved=resolve(main,signatures);
    check(resolved.locals.size()==4,"all local identities distinct");
    check(*resolved.body[1].body[0].expressions[0].args[0].local==0,"initializer sees previous outer local");
    check(*resolved.body[1].body[1].body[0].expressions[0].args[0].local==1,"nested shadowing resolves closest local");
    check(*resolved.body.back().expressions[0].local==0,"outer local restored");
    check(eval({main})==num(7),"shadowing does not mutate outer");
    auto changed=function("main",I,{bind("x",integer(2),true),
        scoped({assign("x",integer(7),StmtKind::MulAssign)}),ret(name("x"))});
    check(eval({changed})==num(14),"outer assignment in child");
    auto inferred=function("main",I,{bind("x",integer(3)),ret(name("x"))});
    auto hir=resolve(inferred,collect_signatures({inferred}));
    check(hir.locals[0].type==I && !hir.locals[0].mutable_binding,"local inference");
}
void branches() {
    auto expensive=eq(overflow(right_site),integer(0));
    check(eval({function("main",B,{ret(apply(ExprKind::And,{boolean(false),expensive}))})})==Value::boolean(false),
          "and short circuit");
    check(eval({function("main",B,{ret(apply(ExprKind::Or,{boolean(true),expensive}))})})==Value::boolean(true),
          "or short circuit");
    reject("E_OVERFLOW",[&]{eval({function("main",B,{ret(apply(ExprKind::And,{boolean(true),expensive}))})});},right_site);
    reject("E_OVERFLOW",[&]{eval({function("main",B,{ret(apply(ExprKind::Or,{boolean(false),expensive}))})});},right_site);
    auto nested=apply(ExprKind::If,{name("choose"),integer(11),apply(ExprKind::If,{boolean(true),integer(22),overflow(right_site)})});
    auto f=function("main",I,{ret(add(integer(100),nested))},{{"choose",B,site}});
    check(eval({f},{Value::boolean(true)})==num(111),"temporary survives selected CFG path");
    check(eval({f},{Value::boolean(false)})==num(122),"temporary survives nested CFG path");
    reject("E_OVERFLOW",[&]{
        eval({function("main",I,{ret(add(overflow(left_site),overflow(right_site)))})});
    },left_site);
    auto both=function("main",I,{conditional(name("choose"),{ret(integer(1))},{ret(integer(2))})},{{"choose",B,site}});
    check(eval({both},{Value::boolean(true)})==num(1),"both return true");
    check(eval({both},{Value::boolean(false)})==num(2),"both return false");
    auto one=function("main",I,{
        bind("x",integer(1),true),
        conditional(name("choose"),{ret(integer(3))},{assign("x",integer(4))}),
        ret(name("x"))
    },{{"choose",B,site}});
    check(eval({one},{Value::boolean(true)})==num(3),"early return");
    check(eval({one},{Value::boolean(false)})==num(4),"one predecessor");
    auto rhs=apply(ExprKind::If,{name("choose"),integer(2),integer(3)});
    auto compound=function("main",I,{bind("x",integer(10),true),
        assign("x",rhs,StmtKind::AddAssign),ret(name("x"))},{{"choose",B,site}});
    check(eval({compound},{Value::boolean(true)})==num(12),"compound assignment retains old value across branching RHS");
    check(eval({compound},{Value::boolean(false)})==num(13),"compound other path");
}
void loops() {
    auto sum=function("main",I,{
        bind("n",integer(0),true),
        bind("sum",integer(0),true),
        loop(less(name("n"),integer(10)),{
            assign("n",integer(1),StmtKind::AddAssign),
            conditional(eq(name("n"),integer(3)),{control(StmtKind::Continue)}),
            scoped({bind("sum",integer(123),true),assign("sum",integer(1),StmtKind::AddAssign)}),
            conditional(eq(name("n"),integer(7)),{control(StmtKind::Break)}),
            assign("sum",name("n"),StmtKind::AddAssign)
        }),
        ret(name("sum"))
    });
    check(eval({sum})==num(18),"loop carried locals, break and continue");
    auto nested=function("main",I,{
        bind("i",integer(0),true),bind("count",integer(0),true),
        loop(less(name("i"),integer(3)),{
            bind("j",integer(0),true),
            loop(less(name("j"),integer(4)),{
                assign("j",integer(1),StmtKind::AddAssign),
                conditional(eq(name("j"),integer(2)),{control(StmtKind::Continue)}),
                conditional(eq(name("j"),integer(4)),{control(StmtKind::Break)}),
                assign("count",integer(1),StmtKind::AddAssign)
            }),
            assign("i",integer(1),StmtKind::AddAssign),
        }),
        ret(name("count"))
    });
    check(eval({nested})==num(6),"break and continue target innermost loop");
    auto never=function("main",I,{loop(boolean(false),{ret(overflow(right_site))}),ret(integer(5))});
    check(eval({never})==num(5),"untaken loop body");
    auto forever=function("main",I,{loop(boolean(true),{}),ret(integer(0))});
    auto m=compile({forever});
    reject("E_LIMIT",[&]{interpret(m,"main",{},ExecutionLimits{50,10});});
}
void functions() {
    // The low-level vector<Definition> API has no implicit core library.
    // A user function named range remains ordinary in that API.
    auto plain_range=function("range",I,{ret(add(name("a"),name("b")))},{{"a",I,site},{"b",I,site}});
    check(eval({plain_range,function("main",I,{ret(call("range",{integer(2),integer(3)}))})})==num(5),
          "raw HIR does not rewrite user range calls");
    auto factorial=function("factorial",I,{
        conditional(less(name("n"),integer(2)),{ret(integer(1))}),
        ret(mul(name("n"),call("factorial",{sub(name("n"),integer(1))})))
    },{{"n",I,site}});
    auto main=function("main",I,{ret(call("factorial",{integer(6)}))});
    std::vector<Definition> defs{main,factorial};
    check(eval(defs)==num(720),"forward and recursive function calls");
    auto sigs=collect_signatures(defs);
    auto positional=sigs.at("factorial"); positional.names.clear();
    check(resolve(main,sigs).dependencies==Signatures{{"factorial",positional}},"positional dependency inventory");
    auto identity = function("identity",I,{ret(name("x"))},{{"x",I,site}});
    auto use=function("main",I,{ret(call("identity",{apply(ExprKind::If,{boolean(false),overflow(right_site),integer(19)})}))});
    check(eval({use,identity})==num(19),"function argument CFG");
    auto pair=function("pair",I,{ret(add(name("a"),name("b")))},{{"a",I,site},{"b",I,site}});
    auto multiple=function("main",I,{ret(call("pair",{integer(11),apply(ExprKind::If,{boolean(true),integer(31),overflow(right_site)})}))});
    check(eval({multiple,pair})==num(42),"earlier call argument preserved across later CFG");
    auto unit=function("main",Type::unit(),{});
    check(eval({unit})==Value::unit(),"implicit Unit function return");
    auto unit_ret=function("main",Type::unit(),{control(StmtKind::Return)});
    check(eval({unit_ret})==Value::unit(),"explicit Unit function return");
}
void related_diagnostics() {
    auto check_related = [](const Definition& f, std::string_view code, std::string_view label) {
        try { compile({f}); }
        catch (const Diagnostic& d) {
            check(d.code==code && d.span==right_site && d.related.size()==1 &&
                  d.related.front().label==label && d.related.front().span==left_site,
                  "diagnostic preserves primary and related declaration spans");
            return;
        }
        throw std::runtime_error("missing diagnostic");
    };
    auto first=bind("x",integer(1));
    first.span=left_site;
    auto second=bind("x",integer(2));
    second.span=right_site;
    check_related(function("main",I,{first,second,ret(name("x"))}),"E_NAME","previous binding");
    second=assign("x",integer(2));
    second.span=right_site;
    check_related(function("main",I,{first,second,ret(name("x"))}),"E_MUTABILITY","immutable binding declared here");
    auto a=function("f",I,{ret(integer(1))}),b=a;
    a.span=left_site; b.span=right_site;
    try { compile({a,b}); }
    catch (const Diagnostic& d) {
        check(d.code=="E_NAME" && d.span==right_site && d.related.size()==1 &&
              d.related.front().label=="previous function" && d.related.front().span==left_site,
              "duplicate function origins");
        return;
    }
    throw std::runtime_error("missing duplicate function diagnostic");
}
void negatives() {
    auto bad = [&](std::string_view code, std::vector<Stmt> body, Type result=I) {
        reject(code,[&]{compile({function("main",result,std::move(body))});});
    };
    bad("E_NAME",{ret(name("missing"))});
    bad("E_NAME",{bind("x",name("x")),ret(name("x"))});
    bad("E_NAME",{bind("x",integer(1)),bind("x",integer(2)),ret(name("x"))});
    bad("E_NAME",{scoped({bind("x",integer(1))}),ret(name("x"))});
    bad("E_MUTABILITY",{bind("x",integer(1)),assign("x",integer(2)),ret(name("x"))});
    bad("E_NAME",{assign("x",integer(1)),ret(integer(1))});
    bad("E_TYPE",{bind("x",boolean(true),false,I),ret(integer(1))});
    bad("E_TYPE",{ret(add(integer(1),boolean(true)))});
    bad("E_TYPE",{ret(apply(ExprKind::And,{boolean(false),integer(1)}))},B);
    bad("E_TYPE",{conditional(integer(1),{ret(integer(1))},{ret(integer(2))})});
    bad("E_TYPE",{ret(apply(ExprKind::If,{boolean(true),integer(1),boolean(true)}))});
    bad("E_TYPE",{loop(integer(1),{}),ret(integer(1))});
    bad("E_RETURN",{conditional(boolean(true),{ret(integer(1))})});
    bad("E_TYPE",{ret(boolean(true))});
    bad("E_TYPE",{control(StmtKind::Return)});
    bad("E_CONTROL",{control(StmtKind::Break),ret(integer(1))});
    bad("E_CONTROL",{control(StmtKind::Continue),ret(integer(1))});
    bad("E_NAME",{ret(integer(0)),ret(name("unknown"))});
    bad("E_NAME",{ret(call("missing",{}))});
    bad("E_HIR",{ret(apply(ExprKind::Add,{integer(1)}))});
    auto callee=function("g",I,{ret(name("x"))},{{"x",I,site}});
    reject("E_ARGUMENT",[&]{compile({callee,function("main",I,{ret(call("g",{}))})});});
    reject("E_TYPE",[&]{compile({callee,function("main",I,{ret(call("g",{boolean(false)}))})});});
    reject("E_TYPE",[&]{compile({callee,function("main",I,{bind("g",integer(1)),ret(call("g",{integer(1)}))})});});
    reject("E_NAME",[&]{compile({callee,callee});});
    reject("E_NAME",[&]{compile({function("main",I,{ret(name("x"))},{{"x",I,site},{"x",I,site}})});});
    reject("E_NAME",[&]{compile({function("main",I,{bind("x",integer(0)),ret(name("x"))},{{"x",I,site}})});});
    reject("E_MUTABILITY",[&]{compile({function("main",I,{assign("x",integer(0)),ret(name("x"))},{{"x",I,site}})});});
    reject("E_LIMIT",[&]{compile({function("main",I,{ret(add(integer(1),integer(2)))})},Limits{{4096},2});});
    reject("E_LIMIT",[&]{compile({function("main",I,{ret(integer(1))})},Limits{{8},256});});
}
}
int main() {
    try {
        scopes(); branches(); loops(); functions(); negatives(); related_diagnostics();
        std::cout << "HIR: " << checks << " checks, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr << "FAILED: " << e.what() << '\n';
        return 1;
    }
}
