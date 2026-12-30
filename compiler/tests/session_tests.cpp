#include "lang/session.hpp"
#include "../src/session_instructions.hpp"
#include "lang/interpreter.hpp"
#include "lang/frontend.hpp"
#include "lang/numeric.hpp"

#include <functional>
#include <iostream>

using namespace lang;
using namespace lang::hir;
namespace {
const Type I=Type::integer(16);
const Type B=Type::boolean();
const Span s{"session.lsyn",0,1};
std::size_t checks{};
void check(bool ok,std::string_view message) {
    ++checks;
    if (!ok) throw std::runtime_error(std::string(message));
}
void rejects(std::string_view code,const std::function<void()>& action) {
    ++checks;
    try { action(); }
    catch (const Diagnostic& d) {
        if (d.code==code) return;
        throw;
    }
    throw std::runtime_error("expected diagnostic "+std::string(code));
}
Value number(int n) { return Value::integer(I,llvm::APInt(I.bits,static_cast<std::uint64_t>(n),false,true)); }
Expr lit(int n) { return {ExprKind::Literal,{},{},number(n),s}; }
Expr truth(bool value) { return {ExprKind::Literal,{},{},Value::boolean(value),s}; }
Expr call(std::string name, std::vector<Expr> args={}) { return {ExprKind::Call,std::move(args),std::move(name),{},s}; }
Stmt ret(Expr e) { return {StmtKind::Return,{},{},{std::move(e)},{},{},s}; }
Definition def(std::string name,Expr e,Type result=I,std::vector<Parameter> parameters={}) {
    return {std::move(name),std::move(parameters),result,{ret(std::move(e))},s};
}
const QueryEvent& event(const QueryReport& report,std::string_view name) {
    for (const auto& f : report.functions) if (f.function==name) return f;
    throw std::runtime_error("missing query event");
}
void clean_equivalent(const Compilation& c,const std::vector<Definition>& defs,std::string_view entry) {
    auto expected=hir::compile(defs);
    check(c.module.get()==expected.get(),"incremental and clean MIR differ");
    check(interpret(c.module,entry)==interpret(expected,entry),"incremental and clean execution differ");
}
void bool_copy_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function choose(inout dest: Bool, first: Bool, other: Bool):
    dest = first

function caller(input: Bool, other: Bool):
    val r: Result[Int, Bool] = Ok(7)
    var flag = other
    choose(inout flag, input, other)
    if input:
        ignore r
    if not flag:
        ignore r
)LANG","bool_copy.lsyn");
    auto first=session.compile(ast);
    check(event(session.compile(ast).report,"caller").reason==QueryReason::Reused,"setter warm cache");
    auto& rhs=ast.functions[0].body[0].expressions[0];
    rhs.name="other";
    rejects("E_MUST_USE",[&]{session.compile(ast);});
    rejects("E_MUST_USE",[&]{hir::compile(ast);});
    rhs.name="first";
    check(session.compile(ast).module.get()==first.module.get(),"restore setter after failed check");
    ast.functions[0].body.push_back(ast.functions[0].body.front());
    ast.functions[0].body.back().expressions[0].name="other";
    rejects("E_MUST_USE",[&]{session.compile(ast);});
}
void queries() {
    CompilerSession session;
    std::vector<Definition> defs{
        def("main",call("a")),def("a",call("b")),def("b",lit(7)),def("unused",lit(8))
    };
    auto first=session.compile(defs);
    check(first.report.misses==4 && first.report.hits==0 && first.report.retained_entries==4,"cold compile");
    check(interpret(first.module,"main")==number(7),"cold evaluation");
    for (const auto& e : first.report.functions) check(e.reason==QueryReason::Missing && e.retained,"cold query reason");
    auto warm=session.compile(defs);
    check(warm.report.hits==4 && warm.report.misses==0,"warm reuse");
    clean_equivalent(warm,defs,"main");
    defs[3]=def("unused",lit(99));
    auto independent=session.compile(defs);
    check(independent.report.hits==3 && independent.report.misses==1,"independent body invalidation");
    check(event(independent.report,"unused").reason==QueryReason::DefinitionChanged,"definition reason");
    check(interpret(independent.module,"unused")==number(99),"updated independent function");
    defs[2]=def("b",lit(42));
    auto body=session.compile(defs);
    check(body.report.hits==3 && body.report.misses==1,"unchanged signature reuses callers");
    check(event(body.report,"a").reason==QueryReason::Reused,"direct caller reuses body");
    check(interpret(body.module,"main")==number(42),"reused caller executes new callee");
    check(interpret(first.module,"main")==number(7),"old verified snapshot remains independent");
    clean_equivalent(body,defs,"main");
    // A changed arity invalidates an unchanged direct caller, which fails.
    defs[2]=def("b",lit(42),I,{{"input",I,s}});
    rejects("E_ARGUMENT",[&]{session.compile(defs);});
    defs[1]=def("a",call("b",{lit(9)}));
    auto repaired=session.compile(defs);
    check(event(repaired.report,"main").reason==QueryReason::Reused,"transitive body-only edit");
    clean_equivalent(repaired,defs,"main");
    // Signature changes without making a caller invalid: a caller that
    // discards the return value still needs to re-lower the call result.
    Definition discarder{"discarder",{},I,{
        {StmtKind::Ignore,{},{},{call("unused")},{},{},s},ret(lit(11))
    },s};
    defs.push_back(discarder);
    session.compile(defs);
    defs[3]=def("unused",truth(true),B);
    auto typechange=session.compile(defs);
    const auto& dependent=event(typechange.report,"discarder");
    check(dependent.reason==QueryReason::DependencyChanged && dependent.dependency=="unused","dependency signature reason");
    check(typechange.report.hits==3 && typechange.report.misses==2,"exact signature invalidation");
    clean_equivalent(typechange,defs,"discarder");
    defs[3]=def("unused",lit(7));
    session.compile(defs);
    auto wrapping=Type::integer(I.bits,OverflowPolicy::Wrapping);
    auto wrapped=Expr{ExprKind::Literal,{},{},Value::integer(wrapping,llvm::APInt(wrapping.bits,7)),s};
    defs[3]=def("unused",wrapped,wrapping);
    auto policychange=session.compile(defs);
    check(event(policychange.report,"discarder").reason==QueryReason::DependencyChanged,
          "same bit width with changed overflow policy invalidates signature-dependent caller");
    check(policychange.report.hits==3 && policychange.report.misses==2,"policy change only invalidates dependents");
    clean_equivalent(policychange,defs,"discarder");
    defs.erase(defs.begin()+3);
    rejects("E_NAME",[&]{session.compile(defs);});
    defs.pop_back();
    auto removed=session.compile(defs);
    check(removed.report.retained_entries==3,"removed functions dropped");
    check(removed.report.hits==3,"unaffected remaining functions reused");
    std::swap(defs[0],defs[2]);
    auto reordered=session.compile(defs);
    check(reordered.report.hits==3,"stable function IDs independent of declaration order");
    clean_equivalent(reordered,defs,"main");
    defs[0].span={"session.lsyn",8,9};
    auto relocated=session.compile(defs);
    check(relocated.report.hits==2 && event(relocated.report,defs[0].name).reason==QueryReason::DefinitionChanged,"source span changes invalidate diagnostics");
    session.clear_cache();
    check(!session.cache_bytes() && !session.cache_entries(),"explicit cache clear");
    check(session.compile(defs).report.misses==3,"clear cache forces recompute");
}
void budgets() {
    std::vector<Definition> defs{def("main",lit(1)),def("a",lit(2)),def("b",lit(3))};
    CompilerSession disabled(SessionLimits{{},0,4096});
    for (int run=0;run<2;++run) {
        auto c=disabled.compile(defs);
        check(c.report.hits==0 && c.report.misses==3 && c.report.charged_bytes==0 && c.report.retained_entries==0,"zero byte budget");
        for (auto e : c.report.functions) check(e.reason==QueryReason::Disabled && !e.retained,"zero budget reason");
        clean_equivalent(c,defs,"main");
    }
    CompilerSession zero_entries(SessionLimits{{},100000,0});
    check(zero_entries.compile(defs).report.charged_bytes==0,"zero entry budget");
    CompilerSession one(SessionLimits{{},100000,1});
    auto c=one.compile(defs);
    check(c.report.retained_entries==1 && c.report.evicted==2,"entry LRU cap");
    check(!event(c.report,"main").retained && event(c.report,"b").retained,"final retention reflects evictions");
    auto next=one.compile(defs);
    check(next.report.hits==1 && event(next.report,"b").reason==QueryReason::Reused,"one retained entry reused");
    clean_equivalent(next,defs,"main");
    CompilerSession measure;
    auto single=measure.compile({defs[0]});
    auto cost=single.report.charged_bytes;
    check(cost>0,"nonzero entry charge");
    CompilerSession elastic;
    auto full=elastic.compile(defs).report.charged_bytes;
    elastic.set_cache_budget(full-1);
    check(elastic.cache_bytes()<full && elastic.cache_entries()==2,"shrinking immediately releases the oldest query");
    elastic.set_cache_budget(full);
    auto grown=elastic.compile(defs);
    check(grown.report.hits==2 && event(grown.report,"main").reason==QueryReason::Missing &&
          grown.report.charged_bytes==full,"growing preserves survivors and readmits the evicted query");
    clean_equivalent(grown,defs,"main");
    elastic.set_cache_budget(0);
    check(!elastic.cache_bytes() && !elastic.cache_entries() && elastic.compile(defs).report.hits==0,
          "zeroing the budget disables retention immediately");
    elastic.set_cache_budget(full);
    check(elastic.compile(defs).report.misses==3 && elastic.compile(defs).report.hits==3,
          "re-enabling the cache starts cold");
    CompilerSession tiny(SessionLimits{{},cost-1,4096});
    auto nofit=tiny.compile({defs[0]});
    check(nofit.report.retained_entries==0 && !nofit.report.charged_bytes,"oversized cache entry bypass");
    std::vector<Value> reserved;
    reserved.reserve(20000);
    reserved.push_back(number(4));
    auto list_type=Type::list(I);
    auto list=Value::list(list_type,std::move(reserved));
    CompilerSession physical(SessionLimits{{},2*1024*1024,4096});
    auto backed=physical.compile({def("main",Expr{ExprKind::Literal,{},{},list,s},list_type)});
    check(!backed.report.retained_entries && !backed.report.charged_bytes &&
          interpret(backed.module,"main").items().front()==number(4),"List backing capacity is charged against semantic cache budget");
    CompilerSession bounded(SessionLimits{{},cost*3,4096});
    for (int i=0;i<1000;++i) {
        defs[0]=def("main",lit(i));
        auto result=bounded.compile(defs);
        check(result.report.charged_bytes<=cost*3 && bounded.cache_bytes()<=cost*3 && bounded.cache_entries()<=3,"bounded repeated edits");
        check(interpret(result.module,"main")==number(i),"no stale results during repeated edits");
    }
    // An invalid bit width must be rejected rather than triggering an APInt
    // assertion during cache-key equality against an earlier valid literal.
    auto malformed=def("main",lit(1));
    measure.compile({malformed});
    malformed.body[0].expressions[0].literal->bits=llvm::APInt(7,1);
    rejects("E_TYPE",[&]{measure.compile({malformed});});
    check(interpret(measure.compile({def("main",lit(8))}).module,"main")==number(8),"failure recovery");
}
void compact_queries() {
    const std::string source="function main() -> Int:\n    return 17 + 3 + 2\n";
    auto ast=frontend::parse(source,"first.lsyn");
    CompilerSession probe;
    const auto exact=probe.compile(ast).report.charged_bytes;
    check(exact>1,"measure nonempty compact cache");
    CompilerSession tight(SessionLimits{{},exact,4096});
    ast.functions[0].body.reserve(4000);
    check(tight.compile(ast).report.charged_bytes==exact && tight.compile(ast).report.hits==1,
          "only retained data counts against exact byte budget");
    CompilerSession short_by_one(SessionLimits{{},exact-1,4096});
    check(!short_by_one.compile(ast).report.retained_entries,"reject a compact entry one byte over budget");
    auto moved=frontend::parse(source,"other.lsyn");
    auto relocated=tight.compile(moved);
    check(relocated.report.misses==1 && relocated.module.get()==hir::compile(moved).get(),
          "identical relative sites in another file invalidate the old locations");

    // Only the method token moves. The enclosing call and receiver have
    // identical byte ranges, and the two functions have identical semantics.
    CompilerSession calls;
    const std::string header="function clean(s: Text) -> Text:\n    return ";
    auto left=frontend::parse(header+"s.trim( )\n","site.lsyn");
    auto right=frontend::parse(header+"s. trim()\n","site.lsyn");
    const auto& before=left.functions.front().body.front().expressions.front();
    const auto& after=right.functions.front().body.front().expressions.front();
    check(before.span==after.span && before.callee_span().begin+1==after.callee_span().begin,
          "method token location is independent of the call span");
    calls.compile(left);
    check(calls.compile(right).report.misses==1 && calls.compile(right).report.hits==1,
          "moving a method name updates the incremental query key exactly once");

    CompilerSession literals;
    auto bytes=Type::bytes();
    auto make_blob=[&](char tail) {
        return def("binary",Expr{ExprKind::Literal,{},{},Value::blob(bytes,std::string{'a',0,tail}),s},bytes);
    };
    literals.compile({make_blob('x')});
    auto changed=literals.compile({make_blob('y')});
    check(changed.report.misses==1 && interpret(changed.module,"binary").data==std::string("a\0y",3),
          "bytes beyond a zero byte participate in the key");
    auto wide=Type::natural(193);
    auto make_wide=[&](unsigned bit) {
        auto n=Value::integer(wide,llvm::APInt::getOneBitSet(193,bit));
        return def("wide",Expr{ExprKind::Literal,{},{},n,s},wide);
    };
    literals.compile({make_wide(191)});
    auto high=literals.compile({make_wide(192)});
    check(high.report.misses==1 && interpret(high.module,"wide").bits[192],
          "high words participate in a wide literal key");
    auto list=Type::list(I);
    auto make_list=[&](int last) {
        auto value=Value::list(list,{number(1),number(last)});
        return def("items",Expr{ExprKind::Literal,{},{},value,s},list);
    };
    literals.compile({make_list(2)});
    check(literals.compile({make_list(2)}).report.hits==1,"equal lists with independent backing compare equal");
    auto edited=literals.compile({make_list(3)});
    check(edited.report.misses==1 && interpret(edited.module,"items").items()[1]==number(3),
          "a changed list item invalidates its cached body");
}
void tuple_queries() {
    auto tuple=Value::tuple({number(7),Value::boolean(true)});
    auto source=def("produce",Expr{ExprKind::Literal,{},{},tuple,s},tuple.type);
    Definition use{"main",{},I,{{StmtKind::Ignore,{},{},{call("produce")},{},{},s},ret(lit(42))},s};
    CompilerSession session;
    auto first=session.compile({source,use});
    check(interpret(first.module,"produce")==tuple,"tuple constant snapshot");
    check(session.compile({source,use}).report.hits==2,"tuple warm reuse");
    tuple=Value::tuple({number(7),number(8)});
    source=def("produce",Expr{ExprKind::Literal,{},{},tuple,s},tuple.type);
    auto changed=session.compile({source,use});
    check(event(changed.report,"main").reason==QueryReason::DependencyChanged,"nested signature leaf invalidates caller");
    check(interpret(changed.module,"produce")==tuple && interpret(first.module,"produce").elements[1]==Value::boolean(true),"tuple snapshots independent");
    auto wide=Value::tuple(std::vector<Value>(512,number(0)));
    auto big_def=def("produce",Expr{ExprKind::Literal,{},{},wide,s},wide.type);
    CompilerSession small(SessionLimits{{},first.report.charged_bytes,4096});
    auto large=small.compile({big_def});
    check(!large.report.retained_entries && !large.report.charged_bytes,"recursive type/value payload charged against cache budget");
    check(interpret(large.module,"produce")==wide,"uncached composite remains executable");
}
void named_product_queries() {
    CompilerSession session;
    auto parse=[](std::string_view source){return frontend::parse(source,"records.lsyn");};
    auto source=parse(R"LANG(function main() -> Int:
    return Pair(a = 3, b = 7).a
function unrelated() -> Int:
    return 42
struct Pair:
    a: Int
    b: Int
)LANG");
    auto first=session.compile(source);
    check(interpret(first.module,"main").str()=="3","constructor dependency baseline");
    check(session.compile(source).report.hits==2,"nominal declarations reuse stable functions");
    std::swap(source.structures[0].fields[0],source.structures[0].fields[1]);
    auto reordered=session.compile(source);
    check(event(reordered.report,"main").reason==QueryReason::DependencyChanged && event(reordered.report,"main").dependency=="Pair",
          "constructor declaration order invalidates only consulted signature");
    check(event(reordered.report,"unrelated").reason==QueryReason::Reused && interpret(reordered.module,"main").str()=="3","unrelated function reused; projection follows new order");
    check(interpret(first.module,"main").str()=="3","old nominal snapshot remains valid");

    auto calls=parse(R"LANG(function positional() -> Int:
    return callee(7)
function named() -> Int:
    return callee(a = 7)
function callee(a: Int) -> Int:
    return a
)LANG");
    session.compile(calls);
    calls.functions[2].parameters[0].name="b";
    calls.functions[2].body[0].expressions[0].name="b";
    auto old=std::move(calls.functions[1]);
    calls.functions.erase(calls.functions.begin()+1);
    auto rename=session.compile(calls);
    check(event(rename.report,"positional").reason==QueryReason::Reused,"positional call need not recompile on parameter rename");
    calls.functions.push_back(old);
    rejects("E_ARGUMENT",[&]{session.compile(calls);});
    calls.functions.back().body[0].expressions[0].labels[0]="b";
    check(interpret(session.compile(calls).module,"named").str()=="7","named call follows corrected contract");
}
void enum_queries() {
    CompilerSession session;
    auto source=frontend::parse(R"LANG(function main() -> Int:
    return match Choice.Some(7):
        case Some(val value):
            value
        case Empty:
            0
function unrelated() -> Int:
    return 42
enum Choice:
    Empty
    Some(value: Int)
)LANG","enum-session.lsyn");
    auto first=session.compile(source);
    check(interpret(first.module,"main").str()=="7","enum dependency baseline");
    check(session.compile(source).report.hits==2,"enum match warm cache");
    std::swap(source.enums[0].variants[0],source.enums[0].variants[1]);
    auto changed=session.compile(source);
    check(event(changed.report,"main").reason==QueryReason::DependencyChanged && event(changed.report,"unrelated").reason==QueryReason::Reused,
          "variant tag changes invalidate constructor and keep unrelated MIR");
    check(interpret(changed.module,"main").str()=="7" && interpret(first.module,"main").str()=="7","enum snapshots have independent tag maps");
    // Adding a variant makes the existing exhaustive match non-exhaustive.
    source.enums[0].variants.push_back({"Extra",{},source.enums[0].span});
    rejects("E_MATCH",[&]{session.compile(source);});
}
void generic_queries() {
    CompilerSession session;
    auto source=frontend::parse(R"LANG(struct Box[T]:
    value: T
function main() -> Int:
    val a = Box(7)
    val b = Box(true)
    return a.value
function unrelated() -> Bool:
    return true
)LANG","generic-session.lsyn");
    auto first=session.compile(source);
    check(interpret(first.module,"main").str()=="7","generic source baseline");
    check(session.compile(source).report.hits==2,"generic warm reuse");
    source.structures[0].fields[0].mutable_field=true;
    auto changed=session.compile(source);
    check(event(changed.report,"main").reason==QueryReason::DependencyChanged &&
          event(changed.report,"unrelated").reason==QueryReason::Reused,"generic owner contract invalidation");
    check(interpret(changed.module,"main").str()=="7","changed generic layout snapshot");

    auto names=frontend::parse(R"LANG(enum A:
    X
enum B:
    X
function choose() -> A:
    return X
)LANG","lookup-session.lsyn");
    session.compile(names);
    check(session.compile(names).report.hits==1,"warm contextual variant lookup");
    auto extra=frontend::parse("function X():\n    pass\n","extra.lsyn");
    names.functions.push_back(extra.functions[0]);
    // The name now denotes a genuine first-class function, but the expected
    // enum type proves that the old contextual variant is shadowed.
    rejects("E_TYPE",[&]{session.compile(names);});
}

void shared_argument_queries() {
    std::string source="type Wide = (";
    for (int i=0;i<512;++i) source+="Int, ";
    source+="Int)\nfunction value[T]() -> Int:\n    return 7\n";
    auto program=[&](int count,bool bad=false) {
        auto text=source;
        for (int i=0;i<count;++i)
            text+="function caller"+std::to_string(i)+"() -> Int:\n    return value::[Wide]()\n";
        if (bad) text+="function broken() -> Int:\n    return true\n";
        return frontend::parse(text,"shared.lsyn");
    };
    auto prepared=hir::prepare(program(2));
    const auto& left=prepared.functions.at(0).body.at(0).expressions.at(0);
    const auto& right=prepared.functions.at(1).body.at(0).expressions.at(0);
    check(left.specialization.size()==1 && right.specialization.size()==1 &&
          &left.specialization[0]==&right.specialization[0] &&
          left.span.begin!=right.span.begin,"resolved type arguments shared without merging call sites");
    auto a=hir::resolve_instance(prepared,0);
    auto b=hir::resolve_instance(prepared,1);
    check(a.specializations.size()==1 && b.specializations.size()==1,"one specialization per wide caller");
    const auto& first=a.specializations.begin()->second;
    const auto& second=b.specializations.begin()->second;
    check(&first.arguments.at(0)==&left.specialization[0] &&
          &second.arguments.at(0)==&first.arguments.at(0) && first.span!=second.span,
          "requests share immutable explicit arguments and preserve independent sites");
    prepared.request(a.specializations,{});
    check(&prepared.instantiated.begin()->second.arguments.at(0)==&first.arguments.at(0),
          "worklist preserves the checked argument block");
    auto independent=a.specializations;
    auto& args=independent.begin()->second.arguments;
    args=first.arguments.values();
    auto peer=args.storage();
    check(&args.at(0)!=&first.arguments.at(0),"independent storage for an equal imported argument");
    prepared.request(independent,{});
    prepared.request(independent,{});
    auto edited=args.values();
    edited[0].elements.back()=Type::boolean();
    args=std::move(edited);
    check(peer.expired(),"comparison memo does not pin the previous argument block");
    rejects("E_HIR",[&]{prepared.request(independent,{});});
    prepared.request(b.specializations,{});
    CompilerSession session;
    auto one=session.compile(program(1)).report.charged_bytes;
    rejects("E_TYPE",[&]{session.compile(program(3,true));});
    check(session.cache_bytes()==one && session.cache_entries()==2,"failed staging releases shared arguments");
    auto many=session.compile(program(4));
    auto full=many.report.charged_bytes;
    check(full<2*one && many.report.hits==2,"resident arguments shared with staged callers");
    session.set_cache_budget(full-1);
    check(session.cache_entries()==4 && session.cache_bytes()>=one,"single eviction keeps shared payload");
    session.set_cache_budget(full);
    auto restored=session.compile(program(4));
    check(restored.report.charged_bytes==full && restored.report.retained_entries==5,"recover evicted caller at exact budget");
    check(session.compile(program(1)).report.charged_bytes==one,"prune extra callers");
    check(session.compile(program(0)).report.charged_bytes==0,"last caller releases payload");
    session.set_cache_budget(one);
    auto tight=session.compile(program(4));
    check(tight.report.charged_bytes<=one && tight.module.get()==many.module.get(),"bounded staged arguments preserve module");
    session.set_cache_budget(0);
    check(!session.cache_entries() && !session.cache_bytes(),"evict all shared arguments");

    // Equal printed names can conceal different nominal field layouts.
    // Rebuild one caller after the edit, forcing a fresh and a replayed
    // request for the same specialization to agree on the entire type.
    CompilerSession layouts;
    auto layout=[](std::string field,std::string suffix) {
        return frontend::parse("struct Box:\n    field: "+field+
            "\ntype Wide = (Box, Box, Box, Box)\nfunction value[T]() -> Int:\n    return 7\n"
            "function first() -> Int:\n    return value::[Wide]()\n"
            "function second() -> Int:\n    return value::[Wide]()"+suffix+"\n","layout.lsyn");
    };
    layouts.compile(layout("Int",""));
    auto changed=layouts.compile(layout("Bool",""));
    check(changed.report.misses>=2,"layout edit invalidates both callers");
    auto edit=layout("Bool"," + 1");
    auto mixed=layouts.compile(edit);
    check(event(mixed.report,"first").reason==QueryReason::Reused &&
          mixed.module.get()==hir::compile(edit).get(),"nominal argument replay agrees with fresh caller");
}

void type_argument_keys() {
    // Change only a reference to a previously encountered list. First
    // occurrences and expression locations remain byte-for-byte identical.
    auto program=[](std::string last) {
        return frontend::parse("function value[T]() -> Int:\n    return 1\n"
            "function caller():\n    ignore value::[Text]()\n    ignore value::[Bool]()\n"
            "    ignore value::["+last+"]()\n","arguments.lsyn");
    };
    CompilerSession session;
    auto first=program("Text"),second=program("Bool");
    session.compile(first);
    auto changed=session.compile(second);
    check(event(changed.report,"caller").reason==QueryReason::DefinitionChanged &&
          changed.module.get()==hir::compile(second).get(),"different repeated type argument changes source key");
    auto warm=session.compile(second);
    check(warm.report.misses==0 && warm.module.get()==changed.module.get(),"ordinals stable across compilations");
    auto nested=frontend::parse(R"LANG(function identity[T](x: T) -> T:
    return x
function twice[T](x: T) -> T:
    return identity::[T](identity::[T](x))
function main() -> (Int, Bool):
    return (twice(42), twice(true))
)LANG","shared-template.lsyn");
    auto cold=session.compile(nested);
    auto replay=session.compile(nested);
    check(replay.report.misses==0 && cold.module.get()==replay.module.get() &&
          interpret(replay.module,"main").str()=="(42, true)","substitution preserves shared template arguments");
    auto partial=frontend::parse(R"LANG(function keep[T, U](tag: T, x: U) -> U:
    ignore tag
    return x
function main() -> (Bool, Text):
    return (keep::[Int](0, true), keep::[Int](1, "ready"))
)LANG","shared-prefix.lsyn");
    auto partial_cold=session.compile(partial);
    auto partial_warm=session.compile(partial);
    check(partial_warm.report.hits==3 && partial_warm.module.get()==partial_cold.module.get() &&
          interpret(partial_warm.module,"main").str()==R"((true, "ready"))",
          "shared explicit prefix keeps independent inferred suffixes");
    auto runs=[](std::string fields) {
        return frontend::parse("type Row = ("+fields+")\nfunction value[T]() -> Int:\n    return 7\n"
            "function caller() -> Int:\n    return value::[Row]()\n","runs.lsyn");
    };
    session.compile(runs("Bool, Bool, Text, Text"));
    auto moved=runs("Bool, Text, Text, Text");
    auto result=session.compile(moved);
    check(event(result.report,"caller").reason==QueryReason::DefinitionChanged &&
          result.module.get()==hir::compile(moved).get(),"type run boundaries affect the specialization");
    // Gray code changes just one field per edit, keeping all spans fixed.
    for (unsigned i=0;i<128;++i) {
        const unsigned mask=i^(i>>1);
        std::string fields;
        for (unsigned bit=0;bit<7;++bit) {
            if (bit) fields+=", ";
            fields+=(mask & (1u<<bit))?"Bool":"Text";
        }
        auto layout=runs(fields);
        auto edited=session.compile(layout);
        auto repeated=session.compile(layout);
        check(edited.report.misses==2 && repeated.report.hits==2 &&
              repeated.module.get()==hir::compile(layout).get(),"single field edit and replay match clean compilation");
    }
}

void nested_type_keys() {
    // Change the final back-reference without changing the order in
    // which Text and Bool variants first appear. The shared prefix is
    // encoded independently in the two functions.
    auto program=[](std::string tail) {
        return frontend::parse("struct Wrap[T]:\n    value: T\n"
            "type Word = Wrap[Wrap[Wrap[Text]]]\ntype Flag = Wrap[Wrap[Wrap[Bool]]]\n"
            "type Row = (Word, Flag, Word, "+tail+")\n"
            "function size[T]() -> Int:\n    return 7\n"
            "function first() -> Int:\n    return size::[Row]()\n"
            "function second() -> Int:\n    ignore size::[Word]()\n    return size::[Row]()\n",
            "nested-keys.lsyn");
    };
    CompilerSession session;
    auto initial=program("Flag");
    auto cold=session.compile(initial);
    auto warm=session.compile(initial);
    check(warm.report.misses==0 && warm.module.get()==cold.module.get(),
          "shared nested type encodings are independent of earlier argument lists");
    auto changed=program("Word");
    auto edited=session.compile(changed);
    check(event(edited.report,"first").reason==QueryReason::DefinitionChanged &&
          event(edited.report,"second").reason==QueryReason::DefinitionChanged &&
          edited.module.get()==hir::compile(changed).get(),"different nested repetition invalidates both callers");
    auto replay=session.compile(changed);
    check(replay.report.misses==0 && replay.module.get()==edited.module.get(),"nested type run after edit");

    // Exercise reuse and displacement within a single type, including
    // nonconsecutive repeats after more than sixteen different arguments.
    auto wide=[](int last) {
        std::string fields;
        for (int i=1;i<=24;++i) fields+="Wrap[Array[Int, "+std::to_string(i)+"]], ";
        return frontend::parse("struct Wrap[T]:\n    value: T\n"
            "type Row = ("+fields+"Wrap[Array[Int, 1]], Wrap[Array[Int, "+std::to_string(last)+"]])\n"
            "function get[T]() -> Int:\n    return 42\n"
            "function probe() -> Int:\n    return get::[Row]()\n","many-types.lsyn");
    };
    for (auto last:{23,22,23}) {
        auto source=wide(last);
        auto first=session.compile(source);
        auto again=session.compile(source);
        check(first.report.misses==2 && again.report.hits==2 && again.module.get()==hir::compile(source).get(),
              "eviction from the type dictionary changes neither identity nor reuse");
    }
}

void generic_function_queries() {
    auto ast=frontend::parse(R"LANG(function pick[T](first: T, second: T) -> T:
    ignore second
    return first
function wrap[T](a: T, b: T) -> T:
    return pick(first = a, second = b)
function main() -> (Int, Bool):
    return (wrap(5, 9), wrap(true, false))
function independent() -> Int:
    return 42
)LANG","instantiation-session.lsyn");
    CompilerSession session;
    auto cold=session.compile(ast);
    check(cold.report.misses==6 && cold.module.get().functions.size()==6,"six concrete functions discovered");
    check(interpret(cold.module,"main").str()=="(5, true)","generic cold body");
    auto warm=session.compile(ast);
    check(warm.report.hits==6 && warm.report.misses==0 && warm.module.get()==cold.module.get(),"warm cache replays transitive specialization demands");
    ast.functions[0].body[0].expressions[0].name="first";
    ast.functions[0].body[1].expressions[0].name="second";
    auto edited=session.compile(ast);
    check(edited.report.hits==4 && edited.report.misses==2 &&
          event(edited.report,"pick::[Int]").reason==QueryReason::DefinitionChanged &&
          event(edited.report,"pick::[Bool]").reason==QueryReason::DefinitionChanged &&
          event(edited.report,"wrap::[Int]").reason==QueryReason::Reused,"generic body edit rebuilds only affected instances");
    check(interpret(edited.module,"main").str()=="(9, false)" && edited.module.get()==hir::compile(ast).get(),"generic edited module equals uncached compile");
    check(interpret(cold.module,"main").str()=="(5, true)","old generic snapshot unaffected");
    auto single=frontend::parse("function main() -> Int:\n    return wrap(5, 9)\n","instantiation-session.lsyn");
    ast.functions[2]=single.functions[0];
    auto pruned=session.compile(ast);
    check(pruned.report.hits==3 && pruned.report.misses==1 && pruned.report.evicted>=2 &&
          pruned.report.retained_entries==4 && pruned.module.get().functions.size()==4,"no longer demanded specializations evicted");
    check(pruned.module.get()==hir::compile(ast).get(),"pruned module equals clean build");
    ast.functions[0].parameters[0].name="left";
    ast.functions[0].body[0].expressions[0].name="left";
    rejects("E_ARGUMENT",[&]{session.compile(ast);});
    ast.functions[1].body[0].expressions[0].labels[0]="left";
    auto repaired=session.compile(ast);
    check(repaired.module.get()==hir::compile(ast).get() && interpret(repaired.module,"main").str()=="9","generic named contract re-resolves caller");
    CompilerSession tiny(SessionLimits{{},1000000,2});
    for (unsigned i=0;i<4;++i) {
        auto c=tiny.compile(ast);
        check(c.report.retained_entries<=2 && c.report.charged_bytes<=1000000 && c.module.get()==repaired.module.get(),"bounded specialization query cache");
    }
    CompilerSession none(SessionLimits{{},0,0});
    auto uncached=none.compile(ast);
    check(uncached.report.hits==0 && uncached.report.charged_bytes==0 && uncached.module.get()==repaired.module.get(),"disabled cache discovers same instances");

    // Replay the cached first edge after a source shift. Changing only
    // the relay closes the growth cycle and must cite the shifted binding.
    std::string source="function grow[T](x: T):\n    val y = [x]\n    relay(y)\n"
                       "function relay[T](x: T):\n    pass\nfunction main():\n    grow(1)\n";
    CompilerSession replay;
    auto parse=[&] { return frontend::parse(source,"growth-session.lsyn"); };
    replay.compile(parse());
    source="\n"+source;
    check(replay.compile(parse()).report.hits==3,"shifted calls retain growth evidence");
    source="\n"+source;
    source.replace(source.find("pass"),4,"grow(x)");
    try {
        replay.compile(parse());
        throw std::runtime_error("expected recursive growth");
    } catch (const Diagnostic& d) {
        bool binding=false;
        for (const auto& note:d.related)
            if (note.span.begin==source.find("[x]") && note.span.end==note.span.begin+3) binding=true;
        check(d.code=="E_LIMIT" && binding,"growth diagnostic points to shifted list initializer");
    }
}

void interface_queries() {
    auto ast=frontend::parse(R"LANG(struct Point:
    value: Int
interface Read:
    function read(self: Self) -> Int
impl Read for Point:
    function read(self: Self) -> Int:
        return 1
function generic[T: Read](x: T) -> Int:
    return x.read()
function main() -> Int:
    return generic(Point(7))
function unrelated() -> Int:
    return 42
)LANG","interface-session.lsyn");
    CompilerSession session;
    auto cold=session.compile(ast);
    check(cold.report.misses==4 && interpret(cold.module,"main").str()=="1","explicit interface demand baseline");
    check(session.compile(ast).report.hits==4,"warm method and interface demands");
    auto literal=frontend::parse("function x() -> Int:\n    return 2\n","replacement.lsyn");
    ast.method_groups[0].methods[0].body[0].expressions[0].literal=literal.functions[0].body[0].expressions[0].literal;
    auto body=session.compile(ast);
    check(body.report.hits==3 && body.report.misses==1 &&
          event(body.report,"<method:Point.read>").reason==QueryReason::DefinitionChanged,
          "method body-only edit reuses constrained callers");
    check(interpret(body.module,"main").str()=="2" && interpret(cold.module,"main").str()=="1","method snapshots independent");
    ast.method_groups[0].interface.reset();
    auto structural=session.compile(ast);
    check(event(structural.report,"main").reason==QueryReason::DependencyChanged &&
          event(structural.report,"main").dependency=="<implements:Point:Read>" &&
          event(structural.report,"generic::[Point]").reason==QueryReason::Reused,
          "removed explicit witness re-proves structural conformance");
    check(interpret(structural.module,"main").str()=="2" && structural.module.get()==hir::compile(ast).get(),"structural proof agrees with cold compile");
    auto extra=frontend::parse(R"LANG(interface Extra:
    function flag(self: Self) -> Bool
extend Point:
    function flag(self: Self) -> Bool:
        return true
)LANG","extra.lsyn");
    ast.interfaces[0].methods.push_back(extra.interfaces[0].methods[0]);
    rejects("E_INTERFACE",[&]{session.compile(ast);});
    ast.method_groups[0].methods.push_back(extra.method_groups[0].methods[0]);
    auto repaired=session.compile(ast);
    check(event(repaired.report,"unrelated").reason==QueryReason::Reused &&
          repaired.module.get()==hir::compile(ast).get(),"interface shape addition changes only dependent facts");
    ast.method_groups[0].methods.erase(ast.method_groups[0].methods.begin());
    rejects("E_INTERFACE",[&]{session.compile(ast);});
    ast.interfaces[0].methods.erase(ast.interfaces[0].methods.begin());
    rejects("E_NAME",[&]{session.compile(ast);}); // body still requires removed method
}

void repeated_interface_queries() {
    const std::string source=R"LANG(struct Box[T]:
    item: T
interface Read[T]:
    function read(self: Self) -> T
extend[T] Box[T]:
    function read(self: Self) -> T:
        return self.item
function pull[X: Read[T], T, Z](x: X, marker: Z) -> T:
    ignore marker
    return x.read()
function probe() -> (Int, Int, Bool, Bool, Int):
    val a = pull(Box(7), true)
    val b = pull(Box(8), "other")
    val c = pull(Box(false), 0)
    val d = pull(Box(true), 1)
    val e = pull(Box(9), true)
    return (a, b, c, d, e)
)LANG";
    auto parse=[](const std::string& text){return frontend::parse(text,"repeated-interface.lsyn");};
    CompilerSession session;
    auto first=session.compile(parse(source));
    auto warm=session.compile(parse(source));
    check(warm.report.hits==6 && first.module.get()==warm.module.get() &&
          interpret(warm.module,"probe").str()=="(7, 8, false, true, 9)",
          "repeated interface equations preserve independently inferred arguments");
    auto invalid=source;
    invalid.insert(invalid.find("    return (a, b"),"    ignore pull::[Box[Int], Bool, Bool](Box(1), true)\n");
    rejects("E_INTERFACE",[&]{session.compile(parse(invalid));});
    auto changed=source;
    changed.replace(changed.find("Box(8)"),6,"Box(3)");
    auto repaired=session.compile(parse(changed));
    check(repaired.module.get()==hir::compile(parse(changed)).get() &&
          interpret(repaired.module,"probe").str()=="(7, 3, false, true, 9)",
          "failed proof leaves no result or stale value on repair");
}

void shared_interface_queries() {
    const std::string source=R"LANG(struct Box[T]:
    item: T
interface Read[T]:
    function read(self: Self) -> T
interface Extra:
    function extra(self: Self) -> Int
extend[T] Box[T]:
    function read(self: Self) -> T:
        return self.item
function first[X: Read[(A, B)], A, B](x: X) -> (A, B):
    return x.read()
function second[V, X: Read[(U, V)], Z, U](x: X, marker: Z) -> (U, V):
    ignore marker
    return x.read()
function same[X: Read[(T, T)], T](x: X) -> (T, T):
    return x.read()
function extra[X: Read[(A, B)] & Extra, A, B](x: X) -> (A, B):
    return x.read()
function probe() -> ((Int, Bool), (Int, Bool)):
    val box = Box((7, true))
    val a = first(box)
    val b = second(box, "marker")
    return (a, b)
)LANG";
    auto parse=[](const std::string& text){return frontend::parse(text,"shared-interface.lsyn");};
    CompilerSession session;
    auto first=session.compile(parse(source));
    check(interpret(first.module,"probe").str()=="((7, true), (7, true))",
          "interface equations map nested holes across reordered declarations");
    for (auto call:{"same(box)", "extra(box)", "second::[Int, Box[(Int, Bool)], Text, Int](box, \"x\")"}) {
        auto bad=source;
        bad.insert(bad.find("    return (a, b)"),std::string("    ignore ")+call+"\n");
        rejects("E_INTERFACE",[&]{session.compile(parse(bad));});
    }
    auto missing=source;
    missing.replace(missing.find("function read(self",missing.find("extend")),13,"function gone");
    rejects("E_INTERFACE",[&]{session.compile(parse(missing));});
    auto repaired=session.compile(parse(source));
    check(repaired.module.get()==hir::compile(parse(source)).get(),"shared interface dependencies survive repair");
}

void parameterized_interface_queries() {
    auto source=frontend::parse(R"LANG(struct Pair[A, B]:
    first: A
    second: B
interface Read[T]:
    function read(self: Self) -> T
extend[T] Pair[T, Int]:
    function read(self: Self) -> T:
        return self.first
function pull[X: Read[T], T](item: X) -> T:
    return item.read()
function main() -> Int:
    val value = pull(Pair(7, 0))
    ignore value
    ignore pull(Pair(8, 0))
    return 42
function independent() -> Bool:
    return true
)LANG","parameterized-session.lsyn");
    CompilerSession session;
    auto first=session.compile(source);
    check(first.report.misses==4 && first.module.get().functions.size()==4,"parameterized demand worklist");
    auto warm=session.compile(source);
    check(warm.report.hits==4 && warm.module.get()==first.module.get(),"parameterized proof and owner demand replay");
    auto alternative=frontend::parse(R"LANG(extend[T] Pair[T, Bool]:
    function read(self: Self) -> T:
        return self.first
)LANG","alternative.lsyn");
    source.method_groups.push_back(alternative.method_groups[0]);
    auto added=session.compile(source);
    check(event(added.report,"main").reason==QueryReason::DependencyChanged &&
          event(added.report,"main").dependency=="<method-family:Pair.read>" &&
          event(added.report,"independent").reason==QueryReason::Reused &&
          event(added.report,"<method:Pair[$0, Int].read>::[Int]").reason==QueryReason::Reused,
          "new disjoint candidate invalidates selection facts not unrelated instance");
    check(added.module.get()==hir::compile(source).get(),"warm and cold family selection equal");
    auto revised=frontend::parse(R"LANG(extend[T] Pair[T, Int]:
    function read(self: Self) -> Bool:
        return true
)LANG","revised.lsyn");
    source.method_groups[0]=revised.method_groups[0];
    auto changed=session.compile(source);
    check(event(changed.report,"main").reason==QueryReason::DependencyChanged &&
          event(changed.report,"pull::[Pair[Int, Int], Bool]").reason==QueryReason::Missing &&
          changed.module.get().functions.size()==4 && changed.report.retained_entries==4,
          "changed method result re-infers interface argument and prunes old instance");
    check(changed.module.get()==hir::compile(source).get() && interpret(changed.module,"main").str()=="42","changed inferred interface matches cold result");
    source.method_groups.erase(source.method_groups.begin());
    rejects("E_INTERFACE",[&]{session.compile(source);});
}

void contract_queries() {
    auto ast=frontend::parse(R"LANG(function positive(x: Int) -> Bool:
    return x > 0
function check(x: Int) -> Int:
    requires positive(x)
    ensures result == x
    return x
function main() -> Int:
    return check(7)
function unrelated() -> Bool:
    return true
)LANG","contract-session.lsyn");
    CompilerSession session;
    auto first=session.compile(ast);
    check(first.report.misses==4 && interpret(first.module,"main").str()=="7","contract baseline");
    check(session.compile(ast).report.hits==4,"contract warm cache");
    auto replacement=frontend::parse("function positive(x: Int) -> Bool:\n    return false\n","replacement.lsyn");
    ast.functions[0].body=replacement.functions[0].body;
    auto body=session.compile(ast);
    check(body.report.hits==3 && body.report.misses==1,"contract callee body change reuses caller");
    rejects("E_PRECONDITION",[&]{interpret(body.module,"main");});
    check(interpret(first.module,"main").str()=="7","old contract snapshot independent");
    ast.functions[1].preconditions.clear();
    auto relaxed=session.compile(ast);
    check(event(relaxed.report,"check").reason==QueryReason::DefinitionChanged &&
          event(relaxed.report,"main").reason==QueryReason::DependencyChanged &&
          event(relaxed.report,"unrelated").reason==QueryReason::Reused,
          "contract edit is signature dependency");
    check(relaxed.module.get()==hir::compile(ast).get() && interpret(relaxed.module,"main").str()=="7","contract edit equals cold build");
    ast.functions[1].postconditions[0].span.begin+=1;
    auto relocated=session.compile(ast);
    check(event(relocated.report,"check").reason==QueryReason::DefinitionChanged &&
          event(relocated.report,"main").reason==QueryReason::Reused,"contract metadata excludes source locations");
    // A generic contract is replayed and checked in its concrete instance.
    auto generic=frontend::parse(R"LANG(function id[T](x: T) -> T:
    ensures result == x
    return x
function main() -> Bool:
    return id(true)
)LANG","generic-contract.lsyn");
    auto g=session.compile(generic);
    check(interpret(g.module,"main")==Value::boolean(true) && session.compile(generic).report.hits==2,"generic contract reuse");
    generic.functions[0].postconditions[0].condition=truth(false);
    auto failure=session.compile(generic);
    check(event(failure.report,"main").reason==QueryReason::DependencyChanged &&
          event(failure.report,"id::[Bool]").reason==QueryReason::DefinitionChanged,"generic contract edit re-specializes");
    rejects("E_POSTCONDITION",[&]{interpret(failure.module,"main");});
}

void refinement_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(type Byte = UInt[8]
distinct type Percent = Byte where value <= 100
struct Window:
    low: UInt[8]
    high: UInt[8]
    invariant low <= high
function percent(x: Byte) -> Percent:
    return Percent(x)
function window(x: Byte) -> Window:
    return Window(x, x)
function unrelated() -> Int:
    return 42
)LANG","refinement.lsyn");
    auto first=session.compile(ast);
    auto x=Value::integer(Type::natural(8),llvm::APInt(8,75));
    check(interpret(first.module,"percent",{x}).str()=="Percent(75)","initial constraint");
    check(session.compile(ast).report.hits==3,"all refinements reusable");
    auto changed=frontend::parse(R"LANG(type Byte = UInt[8]
distinct type Percent = Byte where value <= 50
struct Window:
    low: UInt[8]
    high: UInt[8]
    invariant low <= high
function percent(x: Byte) -> Percent:
    return Percent(x)
function window(x: Byte) -> Window:
    return Window(x, x)
function unrelated() -> Int:
    return 42
)LANG","refinement.lsyn");
    ast.aliases[1].constraint=changed.aliases[1].constraint;
    auto narrowed=session.compile(ast);
    check(event(narrowed.report,"unrelated").reason==QueryReason::Reused &&
          event(narrowed.report,"window").reason==QueryReason::Reused &&
          event(narrowed.report,"percent").reason!=QueryReason::Reused,"constraint change affects dependent function only");
    rejects("E_CONSTRAINT",[&]{interpret(narrowed.module,"percent",{x});});
    check(interpret(first.module,"percent",{x}).str()=="Percent(75)","old verified snapshot retains old constraint");
    ast.structures[0].invariants[0].condition.kind=hir::ExprKind::Less;
    auto stricter=session.compile(ast);
    check(event(stricter.report,"unrelated").reason==QueryReason::Reused &&
          event(stricter.report,"percent").reason==QueryReason::Reused &&
          event(stricter.report,"window").reason!=QueryReason::Reused,"struct invariant changes dependent function only");
    rejects("E_INVARIANT",[&]{interpret(stricter.module,"window",{x});});
    check(stricter.module.get()==hir::compile(ast).get(),"refinement cache matches cold compilation");
}

void checked_conversion_queries() {
    CompilerSession session;
    constexpr std::string_view source=R"LANG(distinct type Pos = Int where value >= 0
function convert(x: Int) -> Result[Pos, ConversionError]:
    return x.try_as::[Pos]()
function unrelated() -> Int:
    return 42
)LANG";
    auto ast=frontend::parse(source,"checked.lsyn");
    auto first=session.compile(ast);
    auto zero=Value::big_integer(llvm::APInt(1,0));
    check(interpret(first.module,"convert",{zero}).bits.isZero(),"initial conversion accepted");
    check(session.compile(ast).report.hits==2,"checked conversion reused");
    ast.aliases[0].constraint->kind=ExprKind::Greater;
    auto second=session.compile(ast);
    check(event(second.report,"convert").reason!=QueryReason::Reused &&
        event(second.report,"unrelated").reason==QueryReason::Reused,"arbitrary bound invalidates only dependent function");
    check(!interpret(second.module,"convert",{zero}).bits.isZero(),"tightened range changes conversion result");
    check(second.module.get()==hir::compile(ast).get(),"checked conversion cache equals cold compile");
    auto extension=frontend::parse(R"LANG(extend Int:
    function try_as[T](self: Self) -> Result[T, ConversionError]:
        return Err(ConversionError.OutOfRange)
)LANG","extension.lsyn");
    ast.method_groups=std::move(extension.method_groups);
    rejects("E_INTERFACE",[&]{session.compile(ast);});
    ast.method_groups.clear();
    check(session.compile(ast).report.hits==2,"rejected core override preserves prior cached snapshot");
}

void checked_construction_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(struct W:
    low: Int
    high: Int
    invariant low <= high
function main() -> Bool:
    return match W.try_create(1, 1):
        case Ok(_):
            true
        case Err(_):
            false
function unrelated() -> Int:
    return 42
)LANG","creation.lsyn");
    auto first=session.compile(ast);
    check(interpret(first.module,"main")==Value::boolean(true),"initial checked constructor");
    check(session.compile(ast).report.hits==2,"constructor cache hit");
    ast.structures[0].invariants[0].condition.kind=ExprKind::Less;
    auto changed=session.compile(ast);
    check(event(changed.report,"main").reason==QueryReason::DependencyChanged &&
          event(changed.report,"unrelated").reason==QueryReason::Reused,"constructor owner metadata invalidates dependent only");
    check(interpret(changed.module,"main")==Value::boolean(false),"tightened invariant becomes Err");
    check(interpret(first.module,"main")==Value::boolean(true),"old snapshot remains valid");
    check(changed.module.get()==hir::compile(ast).get(),"checked constructor cache matches cold compilation");
}

void blob_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function greet() -> Text:
    return "hello"
function main() -> Text:
    return greet() + "!"
function unrelated() -> Int:
    return 42
)LANG","blob.lsyn");
    auto first=session.compile(ast);
    check(interpret(first.module,"main").data=="hello!","blob literal initial");
    check(session.compile(ast).report.hits==3,"blob functions reusable");
    ast.functions[0].body[0].expressions[0].literal=Value::blob(Type::text(),"world");
    auto changed=session.compile(ast);
    check(event(changed.report,"greet").reason==QueryReason::DefinitionChanged &&
        event(changed.report,"main").reason==QueryReason::Reused,"blob value-only edit reuses caller");
    check(interpret(changed.module,"main").data=="world!" && interpret(first.module,"main").data=="hello!","blob snapshots independent");
    check(changed.module.get()==hir::compile(ast).get(),"incremental blob matches cold");
    CompilerSession bounded(SessionLimits{{},first.report.charged_bytes,4096});
    ast.functions[0].body[0].expressions[0].literal=Value::blob(Type::text(),std::string(first.report.charged_bytes+1000,'x'));
    auto large=bounded.compile(ast);
    check(!event(large.report,"greet").retained && interpret(large.module,"greet").data.size()>first.report.charged_bytes,
        "cached blob data charged and oversized definition not retained");
}

void sequence_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function slice(value: Text) -> Text:
    return value[1:]
function character() -> Char:
    return 'a'
function unrelated() -> Int:
    return 42
)LANG","sequence.lsyn");
    auto first=session.compile(ast);
    auto text=Value::blob(Type::text(),"aé😀");
    check(interpret(first.module,"slice",{text}).data=="é😀","initial suffix");
    check(session.compile(ast).report.hits==3,"sequence cache hit");
    ast.functions[0].body[0].expressions[0].slice_mask=2;
    ast.functions[1].body[0].expressions[0].literal=Value::character(0x1f600);
    auto changed=session.compile(ast);
    check(event(changed.report,"slice").reason==QueryReason::DefinitionChanged &&
        event(changed.report,"character").reason==QueryReason::DefinitionChanged &&
        event(changed.report,"unrelated").reason==QueryReason::Reused,"slice presence and Char participate in identity");
    check(interpret(changed.module,"slice",{text}).data=="a" &&
        interpret(first.module,"slice",{text}).data=="é😀","slice snapshots independent");
    check(interpret(changed.module,"character")==Value::character(0x1f600) &&
        interpret(first.module,"character")==Value::character('a'),"Char snapshots independent");
    check(changed.module.get()==hir::compile(ast).get(),"incremental sequence matches cold");

    auto array_match=[](int extent) {
        return frontend::parse("function inspect(items: Array[Result[Int, Bool], "+std::to_string(extent)+
            "]) -> Int:\n    match items:\n        case [Ok(x), *_]:\n            return x\n"
            "        case [Err(_)]:\n            return 0\n","result-gap.lsyn");
    };
    auto exact=session.compile(array_match(1));
    check(session.compile(array_match(1)).report.misses==0,"warm empty gap");
    auto invalid=array_match(2);
    auto& marker=invalid.functions.front().body.front().cases.front().pattern.rest_span;
    check(marker && marker->end-marker->begin==2,"parsed rest marker");
    for (bool warm:{true,false}) {
        try {
            if (warm) session.compile(invalid);
            else hir::compile(invalid);
            check(false,"nonempty gap must reject");
        } catch (const Diagnostic& d) {
            check(d.code=="E_MUST_USE" && d.span==*marker,"warm and cold point at gap");
        }
    }
    check(session.compile(array_match(1)).module.get()==exact.module.get(),"restore empty gap");

    // Changing only the suffix of an earlier arm invalidates the gap proof.
    auto covered_gap=[](std::string suffix) {
        return frontend::parse("function inspect(items: Array[Result[Int, Bool], 3]) -> Int:\n"
            "    return match items:\n        case [Ok(_), Err(_), "+suffix+"]:\n            -1\n"
            "        case [Ok(a), *_, Ok(b)]:\n            a + b\n"
            "        case other:\n            ignore other\n            0\n","covered-gap.lsyn");
    };
    auto covered=session.compile(covered_gap("Ok(_)"));
    check(session.compile(covered_gap("Ok(_)")).report.misses==0,"warm covered gap");
    rejects("E_MUST_USE",[&]{session.compile(covered_gap("Err(_)"));});
    rejects("E_MUST_USE",[&]{hir::compile(covered_gap("Err(_)"));});
    check(session.compile(covered_gap("Ok(_)")).module.get()==covered.module.get(),"restore covered gap");

    // Exhaustive tag discards must not read the element. A capture or
    // literal constraint in the same position still needs a real read.
    auto tags=frontend::parse(R"LANG(function inspect(items: Array[Result[Int, Int], 2]) -> Int:
    return match items:
        case [Err(_) | Ok(_), Ok(_) | Err(_)]:
            7

function extract(items: Array[Result[Int, Int], 2]) -> Int:
    return match items:
        case [Ok(_) | Err(_), Ok(x) | Err(x)]:
            x

function partial(items: Array[Result[Int, Int], 2]) -> Int:
    return match items:
        case [Ok(_) | Err(_), Ok(1) | Err(_)]:
            1
        case [Ok(_) | Err(_), Ok(_)]:
            0
)LANG","tag-discard.lsyn");
    auto module=session.compile(tags).module;
    auto operations=[&](const std::string& name,Op op) {
        std::size_t count=0;
        for (const auto& block:module.function(name).blocks)
            for (const auto& inst:block.instructions) count+=inst.op==op;
        return count;
    };
    check(operations("inspect",Op::Index)==0 && operations("inspect",Op::IsVariant)==0,
          "complete tag discards need no element reads or tag tests");
    check(operations("extract",Op::Index)==1 && operations("extract",Op::VariantProject)>0,
          "payload capture retains its element read");
    check(operations("partial",Op::Index)==2 && operations("partial",Op::IsVariant)>0,
          "partial alternatives retain both tests");
    check(session.compile(tags).report.misses==0,"warm discard pattern summary");
}

void array_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(type Sample = Array[Int, 2]
function size_of(values: Sample) -> UInt[64]:
    return values.length()
function main() -> UInt[64]:
    return size_of(Array(1, 2))
function unrelated() -> Int:
    return 42
)LANG","array.lsyn");
    auto first=session.compile(ast);
    check(interpret(first.module,"main").str()=="2","initial array extent");
    check(session.compile(ast).report.hits==3,"array cached");
    ast.aliases[0].underlying.extent=3;
    auto& call=ast.functions[1].body[0].expressions[0];
    call.args[0].args.push_back(call.args[0].args[1]);
    auto changed=session.compile(ast);
    check(event(changed.report,"size_of").reason==QueryReason::DefinitionChanged &&
        event(changed.report,"main").reason==QueryReason::DefinitionChanged &&
        event(changed.report,"unrelated").reason==QueryReason::Reused,"array shape identity invalidates only affected queries");
    check(interpret(changed.module,"main").str()=="3" && interpret(first.module,"main").str()=="2","array extent snapshots independent");
    check(changed.module.get()==hir::compile(ast).get(),"array cache cold equality");
}

void indexed_assignment_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function update(a: Array[Int, 2]) -> Array[Int, 2]:
    var values = a
    values[0] += 1
    return values
function unrelated() -> Int:
    return 42
)LANG","indices.lsyn");
    auto first=session.compile(ast);
    auto arg=Value::array(Type::array(Type::big_integer(),2),{numeric::parse_integer("10"),numeric::parse_integer("20")});
    check(interpret(first.module,"update",{arg}).elements[0].str()=="11","initial indexed update");
    check(session.compile(ast).report.hits==2,"assignment path cache hit");
    ast.functions[0].body[1].target_path[0].index->literal=numeric::parse_integer("1");
    auto revised=session.compile(ast);
    check(event(revised.report,"update").reason==QueryReason::DefinitionChanged &&
        event(revised.report,"unrelated").reason==QueryReason::Reused,"index expression participates in cache identity");
    check(interpret(first.module,"update",{arg}).elements[0].str()=="11" &&
        interpret(revised.module,"update",{arg}).elements[1].str()=="21","index edit preserves snapshots");
    check(revised.module.get()==hir::compile(ast).get(),"indexed write incremental equals cold");
}

void for_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function source() -> List[Int]:
    return [1, 2]
function main() -> Int:
    var total = 0
    for value in source():
        total += value
    return total
function untouched() -> Int:
    return 42
)LANG","iteration.lsyn");
    auto first=session.compile(ast);
    check(interpret(first.module,"main").str()=="3","initial for cache");
    check(session.compile(ast).report.hits==3,"for warm cache");
    ast.functions[0].body[0].expressions[0].args[0].literal=numeric::parse_integer("10");
    auto revised=session.compile(ast);
    check(event(revised.report,"source").reason==QueryReason::DefinitionChanged &&
        event(revised.report,"main").reason==QueryReason::Reused &&
        event(revised.report,"untouched").reason==QueryReason::Reused,"for source body edit keeps callers");
    check(interpret(revised.module,"main").str()=="12" && interpret(first.module,"main").str()=="3","for old snapshot independent");
    auto& loop=ast.functions[1].body[1];
    loop.pattern->name="element";
    loop.body[0].expressions[0].name="element";
    auto renamed=session.compile(ast);
    check(event(renamed.report,"main").reason==QueryReason::DefinitionChanged &&
        event(renamed.report,"source").reason==QueryReason::Reused,"for binding pattern participates in query identity");
    check(renamed.module.get()==hir::compile(ast).get() && interpret(renamed.module,"main").str()=="12","for cache equals cold semantics");
}

void iterator_queries() {
    CompilerSession session;
    const std::string base=R"LANG(struct Cursor:
    n: Int[32]
extend Cursor:
    function next(self: Self) -> Option[(Int[32], Self)]:
        if self.n <= 0:
            return None
        return Some((self.n, Cursor(self.n - 1)))
function main() -> Int[32]:
    var total: Int[32] = 0
    for item in Cursor(3):
        total += item
    return total
function untouched() -> Int:
    return 42
)LANG";
    auto first=session.compile(frontend::parse(base,"cursor.lsyn"));
    check(interpret(first.module,"main").str()=="6","direct iterator before iter exists");
    auto revised_ast=frontend::parse(base+R"LANG(extend Cursor:
    function iter(self: Self) -> Self:
        return Cursor(self.n + 1)
)LANG","cursor.lsyn");
    auto revised=session.compile(revised_ast);
    check(interpret(revised.module,"main").str()=="10" && interpret(first.module,"main").str()=="6",
          "adding iter changes resolution; old snapshot stays valid");
    check(event(revised.report,"main").reason!=QueryReason::Reused &&
          event(revised.report,"untouched").reason==QueryReason::Reused,
          "negative iter lookup invalidates affected caller but not unrelated function");
    check(revised.module.get()==hir::compile(revised_ast).get(),"iterator query equals cold");
}

void access_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function measure(borrow value: Text) -> UInt[64]:
    return value.byte_length()
function call(value: Text) -> UInt[64]:
    return measure(value)
function twice(value: Text) -> UInt[64]:
    ignore measure(value)
    return measure(value)
function unrelated() -> Bool:
    return true
)LANG","access.lsyn");
    auto first=session.compile(ast);
    check(session.compile(ast).report.hits==4,"access signature warm cache");
    auto data=Value::blob(Type::text(),"abc");
    ExecutionLimits exact;exact.blob_live_bytes=3;
    check(interpret(first.module,"call",{data},exact).str()=="3","borrow initial ownership budget");
    ast.functions[0].parameters[0].mode=hir::ParameterMode::Value;
    auto revised=session.compile(ast);
    check(event(revised.report,"measure").reason==QueryReason::DefinitionChanged &&
        event(revised.report,"call").reason==QueryReason::DependencyChanged &&
        event(revised.report,"twice").reason==QueryReason::DependencyChanged &&
        event(revised.report,"unrelated").reason==QueryReason::Reused,"parameter mode is part of query contract");
    check(revised.module.get()==hir::compile(ast).get(),"mode edit incremental equals cold");
    check(interpret(first.module,"call",{data},exact).str()=="3","old borrow snapshot remains independent");
    check(interpret(first.module,"twice",{data},exact).str()=="3","repeated borrow keeps a single owner");
    check(interpret(revised.module,"call",{data},exact).str()=="3","value mode reuses a final owner");
    ExecutionLimits plenty;
    check(interpret(revised.module,"twice",{data},plenty).str()=="3","value-mode revised call works");
    try { (void)interpret(revised.module,"twice",{data},exact);check(false,"value mode must charge a copy when the input is used again"); }
    catch (const Diagnostic& d) {check(d.code=="E_LIMIT","value call requires duplicate logical payload");}
}

void defer_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function cleanup(inout value: Int):
    value += 1
function main() -> Int:
    var state = 0
    do:
        defer:
            cleanup(inout state)
    return state
function unrelated() -> Int:
    return 42
)LANG","cleanup.lsyn");
    auto first=session.compile(ast);
    check(interpret(first.module,"main").str()=="1","defer dependency initial value");
    check(session.compile(ast).report.hits==3,"defer cache warm");
    // Body-only helper edit need not recreate the caller's cleanup MIR.
    ast.functions[0].body[0].expressions[0].literal=numeric::parse_integer("2");
    auto changed=session.compile(ast);
    check(event(changed.report,"cleanup").reason==QueryReason::DefinitionChanged &&
        event(changed.report,"main").reason==QueryReason::Reused &&
        event(changed.report,"unrelated").reason==QueryReason::Reused,"deferred call body-only dependencies");
    check(interpret(changed.module,"main").str()=="2" && interpret(first.module,"main").str()=="1",
        "defer snapshots stay independent");
    auto& registration=ast.functions[1].body[1].body[0];
    registration.body.push_back(registration.body.front());
    auto twice=session.compile(ast);
    check(event(twice.report,"main").reason==QueryReason::DefinitionChanged &&
        event(twice.report,"cleanup").reason==QueryReason::Reused,"defer action edit invalidates its owner only");
    check(interpret(twice.module,"main").str()=="4" && twice.module.get()==hir::compile(ast).get(),
        "incremental defer equals cold");
}

void resource_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(@noncopyable
struct Key:
    id: Int
function drop[T](take x: T):
    pass
function main():
    val key = Key(9)
    drop(take key)
)LANG","resource.lsyn");
    auto first=session.compile(ast);
    check(session.compile(ast).report.misses==0,"warm noncopyable generic");
    ast.structures.front().resource=true;
    rejects("E_RESOURCE",[&]{session.compile(ast);});
    rejects("E_RESOURCE",[&]{hir::compile(ast);});
    ast.structures.front().resource=false;
    check(session.compile(ast).module.get()==first.module.get(),"restored noncopyable rule");

    auto skipping=[](std::string field) {
        return frontend::parse("struct Key:\n    id: Int\nstruct Box:\n    data: Int\n    extra: "+field+
            "\nfunction read(take box: Box) -> Int:\n    val Box(data = value, *_) = take box\n    return value\n",
            "rest.lsyn");
    };
    auto plain=skipping("Option[Key]");
    auto original=session.compile(plain);
    check(session.compile(plain).report.misses==0,"warm rest binding");
    auto& rest=plain.functions.front().body.front().pattern->rest;
    auto site=rest;
    rest.reset();
    rejects("E_PATTERN",[&]{session.compile(plain);});
    rest=site;
    plain.structures.front().resource=true;
    rejects("E_RESOURCE",[&]{session.compile(plain);});
    rejects("E_RESOURCE",[&]{hir::compile(plain);});
    auto pending=skipping("Option[Result[Int, Bool]]");
    rejects("E_MUST_USE",[&]{session.compile(pending);});
    rejects("E_MUST_USE",[&]{hir::compile(pending);});
    plain.structures.front().resource=false;
    check(session.compile(plain).module.get()==original.module.get(),"restored safe skipped fields");

    // Changing only the earlier pattern must invalidate the proof for *_.
    auto covered=[](std::string value) {
        return frontend::parse("struct Receipt:\n    status: Result[Int, Bool]\n    count: Int\n"
            "function read(item: Receipt) -> Int:\n    return match item:\n"
            "        case Receipt(status = Err("+value+"), *_):\n            -1\n"
            "        case Receipt(count = n, *_):\n            n\n","receipt.lsyn");
    };
    auto complete=session.compile(covered("_"));
    check(session.compile(covered("_")).report.misses==0,"warm covered rest");
    rejects("E_MUST_USE",[&]{session.compile(covered("true"));});
    rejects("E_MUST_USE",[&]{hir::compile(covered("true"));});
    check(session.compile(covered("_")).module.get()==complete.module.get(),"restore covered rest");
}

void copy_policy_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(struct Token:
    id: Int
function same[T](borrow item: T) -> T:
    return item
function main() -> Int:
    val input = Token(5)
    val copied = same(input)
    return copied.id
function unrelated() -> Int:
    return 17
)LANG","copy-policy.lsyn");
    auto first=session.compile(ast);
    check(session.compile(ast).report.misses==0,"warm copy policy");
    ast.structures.front().noncopyable=true;
    rejects("E_COPY",[&]{session.compile(ast);});
    rejects("E_COPY",[&]{hir::compile(ast);});
    ast.structures.front().noncopyable=false;
    auto restored=session.compile(ast);
    check(restored.module.get()==first.module.get() && interpret(restored.module,"main").str()=="5",
          "reverting the copy rule restores the previous behavior");
    ast.functions[0].parameters[0].mode=hir::ParameterMode::Take;
    ast.functions[0].body[0].expressions[0].argument_mode=hir::ParameterMode::Take;
    ast.functions[1].body[1].expressions[0].args[0].argument_mode=hir::ParameterMode::Take;
    ast.structures.front().noncopyable=true;
    auto revised=session.compile(ast);
    check(event(revised.report,"unrelated").reason==QueryReason::Reused &&
          revised.module.get()==hir::compile(ast).get(),"transfer repair preserves unrelated cache entries");
}

void take_queries() {
    {
        CompilerSession policy;
        auto program=frontend::parse(R"LANG(struct Token:
    id: Int
function consume[T](take item: T):
    pass
function trial() -> Option[Bool]:
    val wrapped = Some(Token(5))
    consume(take wrapped?)
    consume(take wrapped?)
    return Some(true)
)LANG","take-propagation.lsyn");
        auto original=policy.compile(program);
        check(policy.compile(program).report.misses==0,"warm take propagation");
        program.structures.front().noncopyable=true;
        rejects("E_MOVE",[&]{policy.compile(program);});
        rejects("E_MOVE",[&]{hir::compile(program);});
        program.structures.front().noncopyable=false;
        check(policy.compile(program).module.get()==original.module.get(),"restore copyable propagation");
    }
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function consume(value: Text) -> UInt[64]:
    return value.byte_length()
function main() -> UInt[64]:
    val text = "abc"
    return consume(text)
function unrelated() -> Int:
    return 42
)LANG","take.lsyn");
    auto first=session.compile(ast);
    check(interpret(first.module,"main").str()=="3","ordinary call first snapshot");
    check(session.compile(ast).report.hits==3,"take signature cache warm");
    ast.functions[0].parameters[0].mode=hir::ParameterMode::Take;
    try { (void)session.compile(ast);check(false,"mode change must invalidate unmarked call"); }
    catch (const Diagnostic& d) {check(d.code=="E_ACCESS","changed take contract invalidates cached call");}
    ast.functions[1].body[1].expressions[0].args[0].argument_mode=hir::ParameterMode::Take;
    auto revised=session.compile(ast);
    check(event(revised.report,"unrelated").reason==QueryReason::Reused,"independent query reused on take edit");
    ExecutionLimits exact;exact.blob_live_bytes=3;
    check(interpret(revised.module,"main",{},exact).str()=="3" &&
        revised.module.get()==hir::compile(ast).get(),"take transfer cache equals cold");
    check(interpret(first.module,"main",{},exact).str()=="3" &&
          first.module.function("consume").parameter_mode(0)==ParameterMode::Value &&
          revised.module.function("consume").parameter_mode(0)==ParameterMode::Take,
          "value and take preserve independent source contracts with identical last-use cost");
}

void packed_instructions() {
    // Exercise every column, including metadata absent in ordinary
    // scalar functions, and empty blocks between nonempty ones.
    std::vector<Function> original(2);
    for (auto& fn:original) {
        fn.blocks.resize(3);
        for (auto b:{0,2}) for (unsigned i=0;i<32;++i) {
            auto& op=fn.blocks[b].instructions.emplace_back();
            op.result={i,I};
            op.op=i%5?Op::Add:Op::Constant;
            if (i%5) op.operands={i-1,i-1};
            else op.literal=number(i+b);
            op.callee="long source function name for instruction archive";
            op.span={"archived instruction site.lsyn",i,i+1};
            op.index=i;
            op.variant=i+1;
            op.diagnostic="test diagnostic";
            op.transferred={1};
            op.task_callees={"first","second"};
            op.joins.checked=3;
        }
    }
    for (bool packed_types:{false,true}) {
        auto expected=original;
        if (packed_types) for (auto& fn:expected) for (auto& b:fn.blocks)
            for (auto& op:b.instructions) op.result.type=Type{};
        auto skeleton=expected;
        detail::MIRCharge full,compact;
        for (const auto& fn:expected) full.function(fn);
        auto archive=detail::InstructionArchive::pack(skeleton,packed_types,compact,full.total());
        check(skeleton==expected,"packing leaves live MIR untouched");
        for (auto& fn:skeleton) {
            for (auto& block:fn.blocks) std::vector<Instruction>().swap(block.instructions);
            compact.function(fn);
        }
        check(archive && compact.total()<full.total(),"sparse literals save charged bytes");
        for (int i=0;i<2;++i) {
            auto copy=skeleton;
            archive->restore(copy);
            check(copy==expected,"lossless instruction replay across blocks and functions");
        }
        auto bypass=expected;
        detail::MIRCharge tiny(1);
        check(!detail::InstructionArchive::pack(bypass,packed_types,tiny,1) && bypass==expected,
              "archive over budget leaves original instructions intact");
    }
}

void marker_edits() {
    // Changing only the delimiter affects both directions of the codec.
    // Compare all instructions and relocated spans, not just hit counts.
    CompilerSession session;
    bool first=true;
    for (auto marker:{"255","254","255"}) {
        const auto text=std::string(R"LANG(@derive(BinaryHeader)
struct Field:
    size: UInt[8]
    @length(size)
    value: Bytes

@derive(BinaryHeader)
struct Packet:
    @until()LANG")+marker+R"LANG()
    fields: List[Field]
    @rest
    payload: Bytes
)LANG";
        auto program=frontend::parse(text,"packet.lsyn");
        auto expected=hir::compile(program);
        auto edited=session.compile(program);
        check(edited.module.get()==expected.get(),"edited marker matches clean MIR");
        if (!first) {
            check(event(edited.report,"scan_Packet").reason==QueryReason::DefinitionChanged &&
                  event(edited.report,"encode_Packet").reason==QueryReason::DefinitionChanged &&
                  event(edited.report,"scan_Field").reason==QueryReason::Reused,
                  "marker edit invalidates both codecs but keeps item scanner");
        }
        auto warm=session.compile(program);
        check(!warm.report.misses && warm.module.get()==expected.get(),"marker warm replay");
        auto shifted=frontend::parse("\n"+text,"packet.lsyn");
        auto moved=session.compile(shifted);
        check(moved.module.get()==hir::compile(shifted).get(),"relocated marker sites");
        check(session.compile(program).module.get()==expected.get(),"restored marker sites");
        first=false;
    }
}

void packed_type_queries() {
    // Both paths through restoration must agree: the shallow repeated
    // subtrees can be copied, deeper ones stay on the explicit stack.
    CompilerSession deep;
    for (int depth:{30,31,32,33,64}) {
        std::string type="Int";
        for (int i=0;i<depth;++i) type="Array["+type+", 1]";
        auto source=frontend::parse("type Row = ("+type+", "+type+", "+type+")\n"
                                    "function echo(x: Row) -> Row:\n    return x\n","deep-cache.lsyn");
        auto fresh=deep.compile(source);
        auto replay=deep.compile(source);
        check(fresh.report.misses==1 && replay.report.hits==1 &&
              replay.module.get()==hir::compile(source).get(),"deep and shallow repeated types round-trip together");
    }
    // The inferred error is both a specialization argument and part of
    // an ABI result with inout writeback. Its physical and nominal trees
    // contain the same nested boxes in different positions.
    const std::string source=R"LANG(struct Box[T]:
    value: T
function top() -> Result[Int]:
    var n = 40
    val error = Box(Box(Box(Box(Box("offline")))))
    val x = update(inout n, error, true)?
    return Ok(x + n)
function update[T](inout n: Int, reason: T, ready: Bool) -> Result[Int]:
    if not ready:
        return Err(reason)
    n += 1
    val get: (Int) -> Int effects [] = x => x + 1
    return Ok(get(0))
)LANG";
    auto parse=[](const std::string& text){return frontend::parse(text,"packed.lsyn");};
    CompilerSession session;
    auto cold=session.compile(parse(source));
    const auto exact=cold.report.charged_bytes;
    check(exact>0 && exact<200000 && cold.report.retained_entries==2,
          "nested specialization and register types retained compactly");
    CompilerSession bounded(SessionLimits{{},exact,2});
    auto initial=bounded.compile(parse(source));
    check(initial.report.charged_bytes==exact && initial.report.retained_entries==2,"packed bundle fits exact budget");
    for (const auto& text:{source,"\n\n"+source,source}) {
        auto warm=bounded.compile(parse(text));
        check(warm.report.hits==2 && warm.module.get()==hir::compile(parse(text)).get() &&
              interpret(warm.module,"top").str().ends_with(".Ok(value = 42)"),
              "replay restores register types, inout result, nested function and moved sites");
    }
    bounded.set_cache_budget(exact-1);
    check(bounded.cache_entries()==1 && bounded.cache_bytes()<exact,"packed bundle eviction");
    bounded.set_cache_budget(exact);
    auto repaired=bounded.compile(parse(source));
    check(repaired.report.hits==1 && repaired.report.charged_bytes==exact &&
          repaired.module.get()==cold.module.get(),"rebuild mixed fresh and packed queries");
    auto changed=source;
    changed.replace(changed.find("\"offline\""),9,"false");
    auto edited=bounded.compile(parse(changed));
    check(edited.module.get()==hir::compile(parse(changed)).get() && !edited.report.hits,
          "nested argument edit cannot reuse a stale result type");
}

void deferred_result_queries() {
    const std::string source=R"LANG(function top() -> Result[Int]:
    return middle("offline", true)

function middle[T](reason: T, ready: Bool) -> Result[Int]:
    val n = check_ready(reason, ready)?
    val add: (Int) -> Int effects [] = x => x + n
    return Ok(add(2))

function check_ready[T](reason: T, ready: Bool) -> Result[Int]:
    if not ready:
        return Err(reason)
    return Ok(40)

function unrelated() -> Int:
    return 17

@entry
function main() -> Result[Unit]:
    assert top()? == 42
    assert unrelated() == 17
    return Ok(())
)LANG";
    auto ast=frontend::parse(source,"deferred.lsyn");
    auto direct=hir::compile(ast);
    const auto& functions=direct.get().functions;
    check(functions.size()==6 && functions[0].name=="top" && functions[1].name=="unrelated" &&
          functions[2].name=="main" && functions[3].name=="middle::[Text]" &&
          functions[4].capture_count==1 && functions[5].name=="check_ready::[Text]",
          "inferred dependencies keep source order and lifted closures next to their owner");
    CompilerSession session;
    auto cold=session.compile(ast);
    auto warm=session.compile(ast);
    check(cold.report.misses==5 && warm.report.hits==5 && cold.module.get()==direct.get() &&
          warm.module.get()==direct.get(),"cached bundles preserve concrete dependency order");
    CompilerSession bounded(SessionLimits{{},1000000,2});
    auto initial=bounded.compile(ast);
    check(initial.report.evicted==3 && initial.report.retained_entries==2 &&
          event(initial.report,"middle::[Text]").retained && event(initial.report,"check_ready::[Text]").retained,
          "only the newest two complete queries survive staging");
    auto partial=bounded.compile(ast);
    check(partial.report.hits==2 && partial.report.evicted==3 && partial.module.get()==direct.get(),
          "staging cannot evict a resident before its last lookup in the same build");
    auto invalid=frontend::parse(R"LANG(function before() -> Int:
    return 1
function another() -> Int:
    return 2
function invalid() -> Int:
    effects []
    return Shared(1).get()
)LANG","unverified.lsyn");
    auto bytes=bounded.cache_bytes();
    rejects("E_EFFECT",[&]{bounded.compile(invalid);});
    check(bounded.cache_bytes()==bytes && bounded.compile(ast).report.hits==2,
          "failed module verification discards staged entries without displacing unrelated residents");
    const auto budget=cold.report.charged_bytes*9/10;
    CompilerSession edits(SessionLimits{{},budget,4096});
    for (int i=0;i<1000;++i) {
        auto text=source;
        auto replace=[&](std::string_view from,std::string_view to) {
            text.replace(text.find(from),from.size(),to);
        };
        replace("\"offline\"",i%3==0?"false":i%3==1?"1":"\"offline\"");
        replace("Ok(40)","Ok("+std::to_string(40+i)+")");
        replace("== 42","== "+std::to_string(42+i));
        auto program=frontend::parse(std::string(i%4,'\n')+text,"deferred.lsyn");
        auto build=edits.compile(program);
        check(build.report.charged_bytes<=budget && build.report.hits+build.report.misses==5,
              "repeated specialization changes stay inside the query budget");
        // The entry point asserts the current payload after the lifted call.
        interpret(build.module,"main");
        if (i%50==0) check(build.module.get()==hir::compile(program).get(),
                            "shifted incremental bundles agree with one-shot MIR");
    }
}
void effect_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function leaf() -> Int:
    return 1
function mid() -> Int:
    return leaf()
function top() -> Int:
    effects []
    return mid()
function contract() -> Int:
    requires mid() == 1
    return 2
)LANG","effects.lsyn");
    auto initial=session.compile(ast);
    check(initial.module.function("top").inferred_effects==0 && initial.module.function("mid").inferred_effects==0,"initial pure summary");
    check(session.compile(ast).report.hits==4,"warm effect graph");
    auto changed=frontend::parse("function leaf() -> Int:\n    return Shared(1).get()\n","effects.lsyn");
    auto previous=ast.functions[0];
    ast.functions[0].body=changed.functions[0].body;
    rejects("E_EFFECT",[&]{session.compile(ast);});
    ast.functions[2].effect_upper.reset();
    rejects("E_EFFECT",[&]{session.compile(ast);}); // cached contract must also be checked
    auto old_contract=ast.functions[3];
    ast.functions[3].preconditions.clear();
    auto new_effect=session.compile(ast);
    check(new_effect.module.function("mid").inferred_effects==effect_identity &&
        new_effect.module.function("top").inferred_effects==effect_identity,"body-only effect edit re-infers cached callers");
    check(event(new_effect.report,"mid").reason==QueryReason::Reused,"body cache stays reusable");
    check(initial.module.function("mid").inferred_effects==0,"verified prior snapshot remains pure");
    ast.functions[0]=previous;
    ast.functions[3]=old_contract;
    auto restored=session.compile(ast);
    check(restored.module.function("mid").inferred_effects==0 && restored.module.get()==hir::compile(ast).get(),
        "effect summaries decrease on fresh graph recomputation");
    auto structural=frontend::parse(R"LANG(struct Box[T]:
    value: T
interface Read:
    function read(self: Self) -> Int:
        effects []
extend[T] Box[T]:
    function read(self: Self) -> Int:
        return 1
function require_read[X: Read](x: X) -> Int:
    return 42
function main() -> Int:
    return require_read(Box(1))
)LANG","effect-proof.lsyn");
    CompilerSession proof;
    auto first=proof.compile(structural);
    check(first.module.get()==hir::compile(structural).get(),"cold proof equivalence");
    auto warm=proof.compile(structural);
    check(warm.report.hits==first.report.misses && warm.module.get()==first.module.get(),"effect proof replay on cache hits");
    auto identity=frontend::parse("function replacement() -> Int:\n    return Shared(1).get()\n","effect-proof.lsyn");
    structural.method_groups[0].methods[0].body=identity.functions[0].body;
    rejects("E_EFFECT",[&]{proof.compile(structural);});
}

void callback_replay_queries() {
    // When the leaf becomes pure, each side of the cycle still carries
    // the old permission for the other. A local equality check would pass.
    auto program=frontend::parse(R"LANG(function leaf(n: Int) -> Int:
    return Shared(n).get()
function a(n: Int) -> Int:
    if n == 0:
        return leaf(n)
    val next = b
    return next(n - 1)
function b(n: Int) -> Int:
    val handlers = Array(a, a)
    return handlers[0](n)
function independent[T](n: T) -> T:
    return Shared(n).get()
function other() -> Int:
    val cb = independent::[Int]
    return cb(7)
)LANG","cycle.lsyn");
    CompilerSession session;
    auto initial=session.compile(program);
    const auto bytes=session.cache_bytes();
    check(initial.module.function("a").inferred_effects==effect_identity &&
        initial.module.function("b").inferred_effects==effect_identity,"cycle starts effectful");
    auto warm=session.compile(program);
    check(!warm.report.misses && warm.report.hits==5 && session.cache_bytes()==bytes &&
        warm.module.get()==initial.module.get(),"nonempty recursive and generic bounds reuse");
    auto edited=frontend::parse("function leaf(n: Int) -> Int:\n    return Shared(n + 1).get()\n","edited.lsyn");
    std::swap(program.functions.front().body,edited.functions.front().body);
    auto same=session.compile(program);
    check(same.report.hits==4 && same.report.misses==1 && same.module.get()==hir::compile(program).get() &&
        interpret(same.module,"a",{Value::big_integer(llvm::APInt(8,4))}).str()=="1",
        "current identity source validates both sides of callback cycle");
    std::swap(program.functions.front().body,edited.functions.front().body);
    auto pure=frontend::parse(R"LANG(function leaf(n: Int) -> Int:
    val unused: (Int) -> Int effects [identity] = independent::[Int]
    return n
)LANG","pure.lsyn");
    std::swap(program.functions.front().body,pure.functions.front().body);
    auto reduced=session.compile(program);
    check(!reduced.module.function("a").inferred_effects && !reduced.module.function("b").inferred_effects &&
        reduced.module.get()==hir::compile(program).get(),"drop circular permission after leaf edit");
    check(event(reduced.report,"other").reason==QueryReason::Reused &&
        reduced.module.function("other").inferred_effects==effect_identity,"independent callback stays cached");
    std::swap(program.functions.front().body,pure.functions.front().body);
    auto raised=session.compile(program);
    check(raised.module.get()==hir::compile(program).get() &&
        event(raised.report,"other").reason==QueryReason::Reused,"independent callback survives refinement");
    session.set_cache_budget(bytes/2);
    check(session.compile(program).module.get()==initial.module.get(),"partial callback eviction preserves effects");
    session.clear_cache();
    check(session.compile(program).module.get()==initial.module.get(),"cold callback replay after reset");

    // Every bit needs its own source. Keeping identity must not allow
    // the cycle to retain io after the last write disappears.
    auto both=frontend::parse(R"LANG(function leaf(n: Int) -> Int:
    ignore stdout.write_line("before")
    return Shared(n).get()
)LANG","both.lsyn");
    std::swap(program.functions.front().body,both.functions.front().body);
    auto combined=session.compile(program);
    check(combined.module.function("a").inferred_effects==(effect_identity|effect_io) &&
        combined.module.get()==hir::compile(program).get(),"new ambient bit reaches callback cycle");
    std::swap(program.functions.front().body,both.functions.front().body);
    auto narrowed=session.compile(program);
    check(narrowed.module.get()==initial.module.get(),"removing one ambient bit from a cycle preserves the other");

    // The unused sibling still creates an identity after leaf becomes
    // pure. It must not justify retaining the selected field's old bit.
    auto check_projection=[&](auto boxed,std::size_t hits=3) {
        CompilerSession fields;
        auto first=fields.compile(boxed);
        check(first.module.function("a").inferred_effects==effect_identity,"initial nested callback bound");
        boxed.functions.front().body=edited.functions.front().body;
        auto kept=fields.compile(boxed);
        check(kept.report.hits==hits && kept.report.misses==1 && kept.module.get()==hir::compile(boxed).get(),
            "only leaf is retyped when the projected callback keeps its permission");
        boxed.functions.front().body=frontend::parse("function leaf(n: Int) -> Int:\n    return n\n","pure.lsyn").functions.front().body;
        auto dropped=fields.compile(boxed);
        check(!dropped.module.function("a").inferred_effects && !dropped.module.function("b").inferred_effects &&
            dropped.module.get()==hir::compile(boxed).get(),"sibling callback cannot support a stale permission");
    };
    check_projection(frontend::parse(R"LANG(struct Box[T]:
    value: T
function leaf(n: Int) -> Int:
    return Shared(n).get()
function other(n: Int) -> Int:
    return Shared(n).get()
function a(n: Int) -> Int:
    if n == 0:
        return leaf(n)
    val rows = Array(Box((other, b)), Box((other, b)))
    val f = rows[0].value[1]
    return f(n - 1)
function b(n: Int) -> Int:
    val handlers = (other, a)
    return handlers[1](n)
)LANG","fields.lsyn"));
    check_projection(frontend::parse(R"LANG(enum Route[L, R]:
    Empty
    Ready(f: L, g: R)
function leaf(n: Int) -> Int:
    return Shared(n).get()
function other(n: Int) -> Int:
    return Shared(n).get()
function a(n: Int) -> Int:
    if n == 0:
        return leaf(n)
    val rows = Array((other, b), (other, b))
    match rows.get(0):
        case Some(pair):
            return pair[1](n - 1)
        case None:
            return n
function b(n: Int) -> Int:
    match Route.Ready(other, a):
        case Route.Ready(_, f):
            return f(n)
        case Route.Empty:
            return n
)LANG","variants.lsyn"));
    check_projection(frontend::parse(R"LANG(function leaf(n: Int) -> Int:
    return Shared(n).get()
function other(n: Int) -> Int:
    return Shared(n).get()
function relay[T](x: T) -> T:
    return x
function pair[L,R](x: L, y: R) -> (L, R):
    return (x, relay(y))
function a(n: Int) -> Int:
    if n == 0:
        return leaf(n)
    val selected = pair(other, b)[1]
    return selected(n - 1)
function b(n: Int) -> Int:
    val ignored = relay(other)
    ignore ignored
    val selected = relay(a)
    return selected(n)
)LANG","factories.lsyn"),5);
    check_projection(frontend::parse(R"LANG(function leaf(n: Int) -> Int:
    return Shared(n).get()
function other(n: Int) -> Int:
    return Shared(n).get()
function relay[T](item: T) -> T:
    return item
function dispatch[T](item: T) -> T:
    val make = relay::[T]
    return make(item)
function a(n: Int) -> Int:
    if n == 0:
        return leaf(n)
    val next = dispatch(b)
    return next(n - 1)
function b(n: Int) -> Int:
    val pair = dispatch((other, a))
    return pair[1](n)
)LANG","indirect.lsyn"),7);
    check_projection(frontend::parse(R"LANG(function leaf(n: Int) -> Int:
    return Shared(n).get()
function other(n: Int) -> Int:
    return Shared(n).get()
function dispatch[T](item: T) -> T:
    val make: () -> T effects [] = () => item
    return make()
function a(n: Int) -> Int:
    if n == 0:
        return leaf(n)
    val next = dispatch(b)
    return next(n - 1)
function b(n: Int) -> Int:
    val pair = dispatch((other, a))
    return pair[1](n)
)LANG","captured.lsyn"),5);
    check_projection(frontend::parse(R"LANG(function leaf(n: Int) -> Int:
    return Shared(n).get()
function other(n: Int) -> Int:
    return Shared(n).get()
function invoke[T,U](f: T, g: U, n: Int) -> Int:
    return f(n)
function forward[T,U](f: T, g: U, n: Int) -> Int:
    return invoke(f, g, n)
function a(n: Int) -> Int:
    if n == 0:
        return leaf(n)
    return forward(b, other, n - 1)
function b(n: Int) -> Int:
    return forward(a, other, n)
)LANG","forward.lsyn"),5);
}

void initializer_peer_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function fallback[T](value: T) -> List[T]:
    return []
function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    return items
function read():
    val keep = x => true
    val fallback_items = fallback(42)
    val alias = fallback_items
    val other = x => true
    val predicate = other
    val copy_predicate = predicate
    val selected = retain([], copy_predicate)
    val copy = selected
    val rows = [copy, alias]
    val items = [retain([], keep), alias, fallback_items]
)LANG");
    auto first=session.compile(frontend::parse(source,"initializer.lsyn"));
    source.replace(source.find("List[T]"),7,"List[Bool]");
    auto ast=frontend::parse(source,"initializer.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "producer edit refreshes callback across intermediate declarations");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "initializer evidence replays after producer change");
}

void generic_peer_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function fallback[T](value: T) -> List[T]:
    return []
function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    return items
function read():
    val keep = x => true
    val items = [retain([], keep), fallback(42)]
)LANG");
    auto first=session.compile(frontend::parse(source,"generic-peer.lsyn"));
    source.replace(source.find("List[T]"),7,"List[Bool]");
    auto ast=frontend::parse(source,"generic-peer.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "generic peer signature change updates sibling callback input");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "generic peer inference replays after signature edit");
}

void collection_peer_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function fallback() -> List[Bool]:
    return []
function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    return items
function read():
    val keep = x => true
    val items = Array(retain([], keep), fallback())
)LANG");
    auto first=session.compile(frontend::parse(source,"elements.lsyn"));
    source.replace(source.find("Bool"),4,"Text");
    auto ast=frontend::parse(source,"elements.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "array element signature change updates sibling callback input");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "collection peer inference replays after element edit");
}

void peer_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function fallback() -> List[Bool]:
    return []
function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    return items
function read():
    val keep = x => true
    val items = match true:
        case true:
            retain([], keep)
        case false:
            fallback()
)LANG");
    auto first=session.compile(frontend::parse(source,"peers.lsyn"));
    source.replace(source.find("Bool"),4,"Text");
    auto ast=frontend::parse(source,"peers.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "sibling signature edit refreshes callback in unchanged match arm");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "match peer input replays after result type edit");
}

void match_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function initial() -> List[Bool]:
    return []
function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    return items
function read():
    val keep = x => true
    var items = initial()
    items = match true:
        case val items if items:
            retain([], keep)
        case _:
            []
)LANG");
    auto first=session.compile(frontend::parse(source,"arms.lsyn"));
    source.replace(source.find("Bool"),4,"Text");
    auto ast=frontend::parse(source,"arms.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "match assignment destination edit refreshes callback despite capture");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "match arm inputs replay after assignment change");
}

void assignment_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function initial() -> List[Bool]:
    return []
function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    return items
function read():
    val keep = x => true
    var items = initial()
    items = retain([], keep)
)LANG");
    auto first=session.compile(frontend::parse(source,"write.lsyn"));
    source.replace(source.find("Bool"),4,"Text");
    auto ast=frontend::parse(source,"write.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "assignment initializer signature edit updates earlier callback input");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "assignment input replays after initializer change");
}

void aggregate_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function use(pair: (Int, (Bool) -> Bool effects [])) -> Int:
    return pair[0]
function read() -> Int:
    val id = x => x
    return use((42, id))
)LANG");
    auto first=session.compile(frontend::parse(source,"product.lsyn"));
    source.replace(source.find("(Bool) -> Bool"),14,"(Text) -> Text");
    auto ast=frontend::parse(source,"product.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "tuple component edit refreshes callback parameter");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "aggregate callback replays after tuple component edit");
}

void nested_contextual_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function carry[T](f: (T) -> T effects []) -> (T) -> T effects []:
    return f
function use(f: (Bool) -> Bool effects []) -> Int:
    return 42
function read() -> Int:
    val id = x => x
    return use(carry(id))
)LANG");
    auto first=session.compile(frontend::parse(source,"outer.lsyn"));
    source.replace(source.find("(Bool) -> Bool"),14,"(Text) -> Text");
    auto ast=frontend::parse(source,"outer.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "outer signature change refreshes nested lambda input");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "nested contextual inputs replay after outer signature edit");
}

void contextual_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function carry[T](f: (T) -> T effects []) -> (T) -> T effects []:
    return f
function read() -> (Bool) -> Bool effects []:
    val id = x => x
    return carry(id)
)LANG");
    auto first=session.compile(frontend::parse(source,"expected.lsyn"));
    source.replace(source.find("(Bool) -> Bool"),14,"(Text) -> Text");
    auto ast=frontend::parse(source,"expected.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "result annotation changes local callback type");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "contextual inputs replay after return type edit");
}

void chained_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function source[T](n: T) -> List[Bool]:
    return []
function consume[S: Iterable[C], C: Iterator[T], T, U](items: S, f: (T) -> U effects []):
    for item in items:
        ignore f(item)
function main():
    val id = x => x
    consume(source(1), id)
)LANG");
    auto first=session.compile(frontend::parse(source,"chain.lsyn"));
    source.replace(source.find("Bool"),4,"Text");
    auto ast=frontend::parse(source,"chain.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "generic producer result edit updates unchanged callback input");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "nested generic call replays after result edit");
}

void iterable_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(struct Source:
    n: Int
struct Cursor:
    n: Int
impl Iterable[Cursor] for Source:
    function iter(self: Self) -> Cursor:
        return Cursor(self.n)
impl Iterator[Bool] for Cursor:
    function next(self: Self) -> Option[(Bool, Self)]:
        return None
function consume[S: Iterable[C], C: Iterator[T], T, U](source: S, transform: (T) -> U effects []):
    for value in source:
        ignore transform(value)
function main(source: Source):
    val id = x => x
    consume(source, id)
)LANG");
    auto first=session.compile(frontend::parse(source,"iter_input.lsyn"));
    for (auto at=source.find("Bool");at!=std::string::npos;at=source.find("Bool",at+4))
        source.replace(at,4,"Text");
    auto ast=frontend::parse(source,"iter_input.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "changing only Iterator item type updates inferred callback on replay");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "unchanged iterator contracts replay");
}

void passed_lambda_queries() {
    CompilerSession session;
    auto source=[](std::string type) {
        return frontend::parse("function accept(f: ("+type+") -> "+type+" effects []):\n    ignore f\n"
            "function main():\n    val id = x => x\n    accept(id)\n","callback_input.lsyn");
    };
    auto first=session.compile(source("Text"));
    auto ast=source("Bool");
    auto changed=session.compile(ast);
    check(changed.report.misses==2 && changed.module.get()==hir::compile(ast).get() &&
        changed.module.get()!=first.module.get(),"callee signature change rechecks unchanged local lambda");
    check(session.compile(ast).report.hits==2,"unchanged callback input replays on cache hit");
}

void nested_lambda_queries() {
    CompilerSession session;
    auto source=[](std::string value) {
        return frontend::parse("function main():\n    val id = x => x\n    if true:\n        for item in ["+
            value+"]:\n            ignore id(item)\n","nested.lsyn");
    };
    auto first=session.compile(source("true"));
    auto ast=source("\"ok\"");
    auto changed=session.compile(ast);
    check(changed.report.misses==1 && changed.module.get()==hir::compile(ast).get() &&
        changed.module.get()!=first.module.get(),"changing only a nested loop source invalidates the lambda");
    check(session.compile(ast).report.hits==1,"nested call input replays on cache hit");
}

void local_callee_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read() -> Bool:
    val check_value = (v: Option[Int]) => v == None
    val apply = x => check_value(x)
    return apply(None)
)LANG");
    auto first=session.compile(frontend::parse(source,"local_callee.lsyn"));
    source.replace(source.find("Int"),3,"Bool");
    auto ast=frontend::parse(source,"local_callee.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "local function signature edit refreshes lambda input");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "replay local function inference after edit");
}

void sibling_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function choose[T](value: T, fallback: T) -> Bool:
    return value == fallback
function fallback() -> Option[Int]:
    return None
function read() -> Bool:
    val apply = x => choose(x, fallback())
    return apply(None)
)LANG");
    auto first=session.compile(frontend::parse(source,"sibling.lsyn"));
    source.replace(source.find("Int"),3,"Bool");
    auto ast=frontend::parse(source,"sibling.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "sibling producer signature edit refreshes lambda input");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "replay sibling inference after edit");
}

void returned_function_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function make(value: Option[Int]) -> Bool:
    return value == None
function read() -> Bool:
    val apply = x => make(x)
    return apply(None)
)LANG");
    auto first=session.compile(frontend::parse(source,"call.lsyn"));
    source.replace(source.find("Int"),3,"Text");
    auto ast=frontend::parse(source,"call.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "callee parameter edit refreshes lambda input even with unchanged result");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "replay function projection after edit");
}

void checked_constructor_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(struct Box:
    item: Option[Int]
function read() -> Result[Box, ConstructionError]:
    val make = x => Box.try_create(x)
    return make(None)
)LANG");
    auto first=session.compile(frontend::parse(source,"checked.lsyn"));
    source.replace(source.find("Int"),3,"Text");
    auto ast=frontend::parse(source,"checked.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "field type edit refreshes checked constructor input");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "reuse checked constructor inference after edit");
}

void returned_constructor_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read() -> Result[Option[Int], Bool]:
    val wrap = x => Ok(x)
    val saved = wrap(None)
    return saved
)LANG");
    auto first=session.compile(frontend::parse(source,"ctor.lsyn"));
    source.replace(source.find("Int], Bool"),10,"Text], Int");
    auto ast=frontend::parse(source,"ctor.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "result edit refreshes both lambda input and error type");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "replay constructor return hints after edit");
}

void returned_collection_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(struct Token:
    id: Int
function build() -> List[Option[Token]]:
    val pack = x => [x, x]
    return pack(None)
)LANG","collection.lsyn");
    auto first=session.compile(ast);
    check(session.compile(ast).report.misses==0,"warm projected list element");
    ast.structures.front().noncopyable=true;
    rejects("E_COPY",[&]{session.compile(ast);});
    rejects("E_COPY",[&]{hir::compile(ast);});
    ast.structures.front().noncopyable=false;
    check(session.compile(ast).module.get()==first.module.get(),"restore copyable projected list element");
}

void returned_product_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read() -> (Option[Int], Option[Bool]):
    val pair = (a, b) => (a, b)
    return pair(None, None)
)LANG");
    auto first=session.compile(frontend::parse(source,"product.lsyn"));
    source.replace(source.rfind("(a, b)"),6,"(b, a)");
    auto ast=frontend::parse(source,"product.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "permuting returned parameters updates both input types");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "replay after permuting the return tuple");
}

void returned_parameter_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read() -> Result[Int, Bool]:
    val id = x => x
    val saved = Ok(42) |> id
    return saved
)LANG");
    auto first=session.compile(frontend::parse(source,"returned.lsyn"));
    source.replace(source.find("Bool"),4,"Text");
    auto ast=frontend::parse(source,"returned.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "return type edit updates the local lambda and constructor");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "replay updated result type through a pipe");
}

void variant_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(enum Reading[T]:
    Sample(left: T, right: Bool)
function read():
    val id = x => x
    ignore id(Sample(42, true))
)LANG");
    auto first=session.compile(frontend::parse(source,"variant.lsyn"));
    std::string fields="left: T, right: Bool";
    source.replace(source.find(fields),fields.size(),"left: Int, right: T");
    auto ast=frontend::parse(source,"variant.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "variant payload edits refresh the inferred enum type");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "replay specialized variant after editing its owner");
}

void constructor_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(struct Entry[T]:
    value: T
    marker: Bool
function read():
    val id = x => x
    val Entry(a, b) = Entry(42, true)
    val capture = y => (a, b)
    ignore id(capture(0))
)LANG");
    auto first=session.compile(frontend::parse(source,"entry.lsyn"));
    source.replace(source.find("value: T\n    marker: Bool"),25,"value: Int\n    marker: T");
    auto ast=frontend::parse(source,"entry.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "changing only the owner schema invalidates the constructor hint");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "replay specialized constructor after a schema edit");
}

void struct_binding_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(struct Pair:
    left: Int
    right: Bool
function read(input: Pair):
    val id = x => x
    val Pair(right = a, left = b) = input
    val capture = y => (a, b)
    ignore id(capture(0))
)LANG");
    auto first=session.compile(frontend::parse(source,"fields.lsyn"));
    source.replace(source.find("right = a, left = b"),19,"left = a, right = b");
    auto ast=frontend::parse(source,"fields.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "changing labels updates the projected types");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "named field projections replay after an edit");
}

void tuple_binding_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read():
    val id = x => x
    val (a, (_, b)) = (true, (0, "ok"))
    val capture = y => (a, b)
    ignore id(capture(0))
)LANG");
    auto first=session.compile(frontend::parse(source,"tuple_capture.lsyn"));
    source.replace(source.find("(a, (_, b))"),11,"(b, (_, a))");
    auto ast=frontend::parse(source,"tuple_capture.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "swapping two leaf names refreshes both capture slots");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "tuple captures replay after the swap");
}

void match_binding_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read():
    val id = x => x
    val token = match 1:
        case 1:
            true
        case _:
            true
    val capture = y => token
    ignore id(capture(0))
)LANG");
    auto first=session.compile(frontend::parse(source,"arms.lsyn"));
    source.replace(source.find("true"),4,"\"ok\"");
    source.replace(source.find("true"),4,"\"no\"");
    auto ast=frontend::parse(source,"arms.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "arm result edit refreshes consumer and producer");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "match binding replays after arm type change");
}

void assignment_sequence_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read() -> Int:
    val double = n => n * 2
    var offset = 0
    offset += 1
    val inc = x => x + offset
    return double(inc(20))
)LANG");
    auto first=session.compile(frontend::parse(source,"write.lsyn"));
    source.replace(source.find("+= 1"),4,"+= 2");
    auto ast=frontend::parse(source,"write.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "same-width edit to a write before capture refreshes the function");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "function replays after editing a write before capture");
}

void intervening_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read():
    val id = x => x
    val token = true
    val capture = y => token
    ignore id(capture(0))
)LANG");
    auto first=session.compile(frontend::parse(source,"intervening.lsyn"));
    source.replace(source.find("true"),4,"\"ok\"");
    auto ast=frontend::parse(source,"intervening.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "capture type edit refreshes consumer and producer");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "capture type replays after edit");
}

void reverse_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read():
    val second = y => y
    val first = x => x
    val alias = first
    ignore second(alias(true))
)LANG");
    auto first=session.compile(frontend::parse(source,"reverse.lsyn"));
    source.replace(source.find("true"),4,"\"ok\"");
    auto ast=frontend::parse(source,"reverse.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "later producer edit refreshes the consumer signature");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "reverse lambda inputs replay after edit");
}

void composed_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function read():
    val first = x => x
    val second = y => y
    val alias = first
    ignore second(alias(true))
)LANG");
    auto first=session.compile(frontend::parse(source,"composition.lsyn"));
    source.replace(source.find("true"),4,"\"ok\"");
    auto ast=frontend::parse(source,"composition.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "producer input edit refreshes the consumer signature");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "composed lambda inputs replay after edit");
}

void producer_lambda_queries() {
    CompilerSession session;
    auto source=std::string(R"LANG(function producer[T](item: T) -> List[T]:
    return []
function main():
    val id = x => x
    ignore id(producer(42))
)LANG");
    auto first=session.compile(frontend::parse(source,"producer.lsyn"));
    source.replace(source.find("List[T]"),7,"List[Bool]");
    auto ast=frontend::parse(source,"producer.lsyn");
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() && changed.module.get()!=first.module.get(),
        "producer edit refreshes the earlier direct lambda input");
    auto warm=session.compile(ast);
    check(warm.report.hits && !warm.report.misses && warm.module.get()==changed.module.get(),
        "direct producer input replays after signature change");
}

void lambda_call_queries() {
    CompilerSession session;
    auto source=[](std::string value) {
        return frontend::parse("function main():\n    val id = x => x\n    ignore id("+value+")\n","implicit.lsyn");
    };
    auto first=session.compile(source("true"));
    auto ast=source("\"ok\"");
    auto changed=session.compile(ast);
    check(changed.report.misses==1 && changed.module.get()==hir::compile(ast).get() &&
        changed.module.get()!=first.module.get(),"changing only a call changes the earlier lambda signature");
    check(session.compile(ast).report.hits==1,"unchanged implicit parameters hit session cache");
    auto alias=[](std::string value) {
        return frontend::parse("function main():\n    val id = x => x\n    val copy = id\n"
            "    val again = copy\n    ignore again("+value+")\n","alias.lsyn");
    };
    auto before=session.compile(alias("true"));
    auto edited=alias("\"ok\"");
    auto after=session.compile(edited);
    check(after.report.misses==1 && after.module.get()==hir::compile(edited).get() &&
        after.module.get()!=before.module.get(),"editing an alias call invalidates the lambda signature");
    check(session.compile(edited).report.hits==1,"alias call replays after changing its input");
}

void typed_lambda_queries() {
    CompilerSession session;
    auto source=[](std::string type) {
        return frontend::parse("function main():\n    val id = (v: "+type+") => v\n    ignore id\n","typed.lsyn");
    };
    auto first=session.compile(source("Text"));
    auto ast=source("Bool");
    auto changed=session.compile(ast);
    check(changed.report.misses==1 && changed.module.get()==hir::compile(ast).get() &&
        changed.module.get()!=first.module.get(),"same-length lambda annotation edit invalidates cached body");
    check(session.compile(ast).report.hits==1,"unchanged typed lambda reuses cached body");
}

void inferred_thunk_queries() {
    auto ast=frontend::parse(R"LANG(function leaf(n: Int) -> Int:
    return n
function read(n: Int) -> Int:
    val create = () => (() => leaf(n))
    val callback = create()
    return callback()
)LANG","thunk.lsyn");
    CompilerSession session;
    auto first=session.compile(ast);
    auto pure=ast.functions.front().body;
    auto edit=frontend::parse("function leaf(n: Int) -> Int:\n    return Shared(n + 1).get()\n","edit.lsyn");
    ast.functions.front().body=edit.functions.front().body;
    auto changed=session.compile(ast);
    check(changed.module.get()==hir::compile(ast).get() &&
        changed.module.function("read").inferred_effects==effect_identity &&
        interpret(changed.module,"read",{numeric::parse_integer("41")}).str()=="42","nested lambda acquires transitive effect after edit");
    auto warm=session.compile(ast);
    check(warm.report.hits==2 && !warm.report.misses && warm.module.get()==changed.module.get(),
        "nested lambda effect replays on cache hit");
    ast.functions.front().body=pure;
    auto restored=session.compile(ast);
    check(restored.module.get()==first.module.get() && !restored.module.function("read").inferred_effects,
        "removing transitive effect restores initial nested lambda types");
}

void callable_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function leaf(x: Int) -> Int:
    return x
function main() -> Int:
    val cb: (Int) -> Int effects [] = leaf
    return cb(7)
function unused_reference() -> Int:
    val cb: (Int) -> Int effects [] = leaf
    return 1
)LANG","callable-session.lsyn");
    auto first=session.compile(ast);
    check(interpret(first.module,"main").str()=="7" && session.compile(ast).report.hits==3,"callable warm reuse");
    auto changed=frontend::parse("function leaf(x: Int) -> Int:\n    return Shared(x).get()\n","replacement.lsyn");
    auto old=ast.functions[0].body;
    ast.functions[0].body=changed.functions[0].body;
    rejects("E_EFFECT",[&]{session.compile(ast);});
    ast.functions[0].body=old;
    auto fixed=session.compile(ast);
    check(fixed.module.get()==hir::compile(ast).get() && event(fixed.report,"main").reason==QueryReason::Reused,
        "invalid inferred reference bound rechecked on cache replay");
    auto implicit=frontend::parse(R"LANG(function leaf(x: Int) -> Int:
    return x
function relay(x: Int) -> Int:
    return leaf(x)
function main() -> Int:
    val callbacks = Array(relay, relay)
    return callbacks[0](8)
)LANG","implicit-callback.lsyn");
    check(interpret(session.compile(implicit).module,"main").str()=="8","implicit callback table");
    auto original=implicit.functions[0].body;
    implicit.functions[0].body=changed.functions[0].body;
    auto widened=session.compile(implicit);
    check(widened.module.function("main").inferred_effects==effect_identity &&
        widened.module.get()==hir::compile(implicit).get() &&
        session.compile(implicit).module.get()==widened.module.get(),
        "callback table widens after a transitive body edit");
    auto hot=session.compile(implicit);
    check(hot.report.hits==3 && !hot.report.misses && hot.module.get()==widened.module.get(),
        "unchanged nonempty callback bounds reuse all three definitions");
    auto added=frontend::parse("function extra() -> Int:\n    return 3\n","extra.lsyn");
    implicit.functions.push_back(added.functions.front());
    auto unrelated=session.compile(implicit);
    check(unrelated.report.hits==3 && unrelated.report.misses==1 &&
        unrelated.module.get()==hir::compile(implicit).get(),"new unrelated function preserves callback cache");
    implicit.functions.pop_back();
    auto same=frontend::parse("function leaf(x: Int) -> Int:\n    return Shared(x + 1).get()\n","same.lsyn");
    implicit.functions[0].body=same.functions[0].body;
    auto preserved=session.compile(implicit);
    check(preserved.report.hits==2 && preserved.report.misses==1 &&
        interpret(preserved.module,"main").str()=="9" && preserved.module.get()==hir::compile(implicit).get(),
        "same permission leaf edit reuses callback and relay");
    implicit.functions[0].body=original;
    auto client=frontend::parse(R"LANG(function client() -> Int:
    effects []
    val callback = main
    return callback()
)LANG","client.lsyn");
    implicit.functions.push_back(client.functions.front());
    auto restored=session.compile(implicit);
    check(restored.module.get()==hir::compile(implicit).get() && !restored.module.function("main").inferred_effects &&
        interpret(restored.module,"client").str()=="8",
        "transitive implicit callback permission rechecked on cache replay");
    auto higher=frontend::parse(R"LANG(function identity[T](x: T) -> T:
    effects []
    return x
function main() -> Int:
    val cb: (Int) -> Int effects [] = identity
    return cb(7)
)LANG","callable-generics.lsyn");
    auto initial=session.compile(higher);
    auto again=session.compile(higher);
    check(again.report.hits==initial.report.misses && again.module.get()==initial.module.get(),
        "generic reference specialization replay");
    auto fields=frontend::parse(R"LANG(struct Holder:
    callback: (Int) -> Int effects []
function identity(x: Int) -> Int:
    effects []
    return x
function main() -> Int:
    val item = Holder(identity)
    return item.callback(7)
)LANG","callable-field.lsyn");
    auto before=session.compile(fields);
    check(interpret(before.module,"main").str()=="7","invoke field");
    auto extra=frontend::parse(R"LANG(extend Holder:
    function callback(self: Self, x: Int) -> Int:
        return x + 1
)LANG","method.lsyn");
    fields.method_groups=extra.method_groups;
    auto after=session.compile(fields);
    check(event(after.report,"main").reason==QueryReason::DependencyChanged &&
        interpret(after.module,"main").str()=="8","new receiver method invalidates callable field fallback");
}

void closure_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(type Fn = (Int) -> Int effects []
function leaf(x: Int) -> Int:
    return x + 1
function identity[T](value: T) -> T:
    return value
function factory(offset: Int) -> Fn:
    return x => identity(leaf(x + offset))
function main() -> Int:
    val cb = factory(5)
    return cb(1)
)LANG","closure-session.lsyn");
    auto first=session.compile(ast);
    check(interpret(first.module,"main").str()=="7" && first.module.get()==hir::compile(ast).get(),"lifted lambda and nested demand cold parity");
    auto warm=session.compile(ast);
    check(warm.report.hits==first.report.misses && warm.module.get()==first.module.get(),"parent cache bundle replays lifted body and generic demands");
    auto changed=frontend::parse("function leaf(x: Int) -> Int:\n    return Shared(x).get()\n","replacement.lsyn");
    auto old=ast.functions[0].body;ast.functions[0].body=changed.functions[0].body;
    rejects("E_EFFECT",[&]{session.compile(ast);});
    ast.functions[0].body=old;
    auto recovered=session.compile(ast);
    check(recovered.module.get()==hir::compile(ast).get() && event(recovered.report,"factory").reason==QueryReason::Reused,
        "cached lambda effect upper rechecked after callee body edit");
    ast.functions[0].parameters[0].type=Type::boolean();
    rejects("E_TYPE",[&]{session.compile(ast);});
    ast.functions[0].parameters[0].type=Type::big_integer();
    auto restored=session.compile(ast);
    check(restored.module.get()==hir::compile(ast).get(),"lambda body dependency invalidates parent query");
}

void console_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function leaf():
    ignore console.write("x")
function caller():
    leaf()
)LANG","console-session.lsyn");
    auto first=session.compile(ast);
    check(first.module.function("caller").inferred_effects==effect_io,"cold IO effect propagates");
    auto warm=session.compile(ast);
    check(warm.report.hits==2 && warm.module.get()==first.module.get(),"cached console effect reverified");
    auto replacement=frontend::parse("function leaf():\n    pass\n","pure.lsyn");
    ast.functions[0].body=replacement.functions[0].body;
    auto pure=session.compile(ast);
    check(event(pure.report,"caller").reason==QueryReason::Reused && pure.module.function("caller").inferred_effects==0,
        "reused caller drops inferred IO effect after callee edit");
    auto replaced=frontend::parse("function replacement(text: Text) -> Result[Unit, ConsoleError]:\n    return Ok(())\n","raw.lsyn");
    replaced.functions[0].name="console.write";
    ast.functions[0].body=frontend::parse("function leaf():\n    ignore console.write(\"x\")\n","leaf.lsyn").functions[0].body;
    auto intrinsic=session.compile(ast);
    check(intrinsic.module.function("caller").inferred_effects==effect_io,"restored intrinsic");
    ast.functions.push_back(replaced.functions[0]);
    auto shadow=session.compile(ast);
    check(event(shadow.report,"leaf").reason==QueryReason::DependencyChanged && shadow.module.function("caller").inferred_effects==0 &&
        shadow.module.get()==hir::compile(ast).get(),"intrinsic negative dependency invalidated by actual qualified symbol");
    ast.functions.pop_back();
    auto source_shadow=frontend::parse(R"LANG(struct console:
    pass
extend console:
    function write(text: Text) -> Result[Unit, ConsoleError]:
        effects []
        return Ok(())
)LANG","module.lsyn");
    ast.structures=source_shadow.structures;
    ast.method_groups=source_shadow.method_groups;
    auto method=session.compile(ast);
    check(method.module.function("caller").inferred_effects==0 && method.module.get()==hir::compile(ast).get(),
        "source associated method shadows core console namespace");
    ast.method_groups.clear();
    ast.structures.clear();
    auto restored=session.compile(ast);
    check(restored.module.function("caller").inferred_effects==effect_io && restored.module.get()==hir::compile(ast).get(),
        "removing source method restores console effect");

}

void script_queries() {
    CompilerSession session;
    auto ast=frontend::parse(R"LANG(function step() -> Result[Int, Bool]:
    return Ok(1)
val value = step()?
assert value == 1
)LANG","script-session.lsyn");
    auto first=session.compile(ast);
    auto name=std::string(implicit_script_name);
    check(first.module.entrypoint().implicit_script && first.module.entrypoint().result==Type::result(Type::unit(),Type::boolean()),
        "cold script signature inferred");
    auto warm=session.compile(ast);
    check(warm.report.hits==2 && warm.module.get()==first.module.get(),"warm script retained without a callable signature");
    auto edited=frontend::parse("function step() -> Result[Int, Bool]:\n    return Ok(2)\n","edit.lsyn");
    ast.functions[0].body=edited.functions[0].body;
    auto reused=session.compile(ast);
    check(event(reused.report,name).reason==QueryReason::Reused,"script cache survives body-only callee edit");
    rejects("E_ASSERT",[&]{interpret(reused.module,name);});
    auto changed=frontend::parse("function step() -> Result[Int, Text]:\n    return Err(\"failure\")\n","edit.lsyn");
    ast.functions[0].result=changed.functions[0].result;
    ast.functions[0].body=changed.functions[0].body;
    auto retyped=session.compile(ast);
    check(event(retyped.report,name).reason==QueryReason::DependencyChanged &&
        retyped.module.entrypoint().result==Type::result(Type::unit(),Type::text()) &&
        retyped.module.get()==hir::compile(ast).get(),"script re-infers error after callee signature change");
    auto script=frontend::parse("pass\n","script-session.lsyn");
    ast.script_body=script.script_body;ast.script_span=script.script_span;
    auto no_error=session.compile(ast);
    check(event(no_error.report,name).reason==QueryReason::DefinitionChanged &&
        no_error.module.entrypoint().result==Type::unit(),"editing script removes propagation type");
    ast.script_span.reset();
    auto absent=session.compile(ast);
    rejects("E_ENTRY",[&]{absent.module.entrypoint();});
    ast.script_span=script.script_span;
    auto restored=session.compile(ast);
    check(event(restored.report,name).reason==QueryReason::Missing && restored.module.get()==hir::compile(ast).get(),
        "script removal evicts cache; restoration is cold");
}

Program module_project(std::string_view root,std::string_view left,std::string_view selected,bool mocked=false,bool hidden=false) {
    auto namespaces=std::make_shared<SourceNamespaces>();
    auto register_functions=[&](Program& program,const std::string& module,const std::string& file) {
        auto& scope=namespaces->files[file];
        scope.module=module;
        auto& symbols=namespaces->modules[module];
        for (auto& fn:program.functions) {
            auto identity=module_identity(module,fn.name);
            scope.direct.emplace(fn.name,identity);
            symbols.emplace(fn.name,ModuleSymbol{identity,!(hidden && module=="left"),fn.span});
            fn.name=std::move(identity);
        }
    };
    auto program=frontend::parse(root,"app.lsyn");
    register_functions(program,"app","app.lsyn");
    auto& app=namespaces->files.at("app.lsyn");
    app.direct.emplace("chosen",module_identity(selected,"score"));
    app.qualifiers.emplace("qualified","left");
    if (mocked) app.qualifiers.emplace("console","mock");
    for (const auto& module:{std::string("left"),std::string("right"),std::string("mock")}) {
        auto text=left;
        if (module=="right") text="function score() -> Int:\n    return 20\n";
        if (module=="mock") text="function write_line(line: Text) -> Result[Unit, ConsoleError]:\n    return Ok(())\n";
        auto file=module+".lsyn";
        auto dependency=frontend::parse(text,file);
        register_functions(dependency,module,file);
        for (auto& fn:dependency.functions) program.functions.push_back(std::move(fn));
    }
    for (auto& enumeration:program.enums) {
        auto identity=module_identity("app",enumeration.name);
        app.direct.emplace(enumeration.name,identity);
        namespaces->modules.at("app").emplace(enumeration.name,ModuleSymbol{identity,false,enumeration.span});
        enumeration.name=std::move(identity);
    }
    program.namespaces=std::move(namespaces);
    return program;
}

void module_queries() {
    const std::string root=R"LANG(function main() -> Int:
    val selected: () -> Int effects [] = () => chosen()
    return selected()
function through_module() -> Int:
    return qualified.score()
function output():
    ignore console.write_line("hello")
function make():
    ignore Some(7)
)LANG";
    constexpr std::string_view initial="function score() -> Int:\n    return 10\n";
    constexpr std::string_view edited="function score() -> Int:\n    return 123456\n";
    CompilerSession session;
    auto equivalent=[&](const Program& program) {
        auto current=session.compile(program);
        check(current.module.get()==hir::compile(program).get(),"scoped warm MIR differs from cold MIR");
        return current;
    };
    auto first=equivalent(module_project(root,initial,"left"));
    check(interpret(first.module,"app::main").str()=="10","base imported lambda target");
    auto warm=equivalent(module_project(root,initial,"left"));
    check(warm.report.misses==0 && warm.report.hits==first.report.misses,"all unchanged scoped queries reused");
    auto body=equivalent(module_project(root,edited,"left"));
    check(body.report.misses==1 && event(body.report,"left::score").reason==QueryReason::DefinitionChanged,
          "body edit checks only the imported definition with unchanged signature");
    check(interpret(body.module,"app::main").str()=="123456" && interpret(first.module,"app::main").str()=="10",
          "reused closure calls the new implementation without changing the prior snapshot");
    auto retarget=equivalent(module_project(root,edited,"right"));
    const auto& lookup=event(retarget.report,"app::main");
    check(retarget.report.misses==1 && lookup.reason==QueryReason::NameResolutionChanged && lookup.dependency=="chosen",
          "retargeting an alias with the same signature invalidates the lambda's function bundle");
    check(interpret(retarget.module,"app::main").str()=="20","lambda follows the resolved alias rather than a stale canonical identity");
    auto mock=equivalent(module_project(root,edited,"right",true));
    check(mock.report.misses==1 && event(mock.report,"app::output").reason==QueryReason::NameResolutionChanged &&
          mock.module.function("app::output").inferred_effects==0 && retarget.module.function("app::output").inferred_effects==effect_io,
          "adding a namespace alias displaces a previously unqualified core fallback");
    auto enum_source=root+"enum Local:\n    Some(value: Int)\n";
    auto new_variant=equivalent(module_project(enum_source,edited,"right",true));
    const auto& variant_event=event(new_variant.report,"app::make");
    check(new_variant.report.misses==1 && variant_event.reason==QueryReason::DependencyChanged &&
          variant_event.dependency=="<variant:app:Some>","a newly available scoped enum variant invalidates the core variant fallback");
    auto concealed=module_project(enum_source,edited,"right",true,true);
    auto assert_private=[&](auto&& compile) {
        try {compile();}
        catch (const Diagnostic& d) {
            check(d.code=="E_VISIBILITY" && d.span.file=="app.lsyn" && d.span.begin==root.find("qualified.score")+std::string_view("qualified.").size() &&
                  d.span.end==d.span.begin+std::string_view("score").size() &&
                  !d.related.empty() && d.related.front().span.file=="left.lsyn","visibility error reports the original use and declaration");
            return;
        }
        throw std::runtime_error("private imported member was reused");
    };
    assert_private([&]{session.compile(concealed);});
    assert_private([&]{hir::compile(concealed);});
    equivalent(module_project(enum_source,edited,"right",true));
    CompilerSession cold(SessionLimits{{},0,4096});
    auto uncached=cold.compile(module_project(enum_source,edited,"right",true));
    check(uncached.report.hits==0 && uncached.report.charged_bytes==0 && uncached.module.get()==new_variant.module.get(),
          "zero-budget scoped queries remain equivalent and retain no data");
}

void shifted_queries() {
    constexpr std::string_view suffix=R"LANG(function identity[T](value: T) -> T:
    return value
function expand(value: Int) -> Int:
    requires value >= 0
    val wrap: (Int) -> Int effects [] = n => identity(n)
    defer:
        ignore wrap(3)
    return match Some(wrap(value)):
        case Some(found):
            found
        case None:
            0
@entry
function main():
    assert expand(7) == 8, "position"
)LANG";
    const auto before=std::string("function edited() -> Int:\n    return 1\n\n")+std::string(suffix);
    const auto after=std::string("function edited() -> Int:\n    val a = 300\n    return a\n\n")+std::string(suffix);
    auto check_snapshot=[&](CompilerSession& session,const std::string& source) {
        auto program=frontend::parse(source,"shift.lsyn");
        auto current=session.compile(program);
        check(current.module.get()==hir::compile(program).get(),"rebased MIR including source positions matches a cold compile");
        try {interpret(current.module,"main");}
        catch (const Diagnostic& d) {
            check(d.code=="E_ASSERT" && d.span.begin==source.find("assert expand"),"rebased runtime assertion selects the edited source offset");
            return current;
        }
        throw std::runtime_error("expected assertion failure after reusing body");
    };
    CompilerSession session;
    check_snapshot(session,before);
    auto moved=check_snapshot(session,after);
    check(moved.report.misses==1 && event(moved.report,"expand").reason==QueryReason::Reused &&
          event(moved.report,"main").reason==QueryReason::Reused,"length-changing edit preserves later functions and the lifted lambda");
    check(check_snapshot(session,before).report.misses==1,"shifting source locations backwards also reuses unchanged functions");
    auto invalid=after;
    invalid.replace(invalid.find("return value"),12,"return true");
    auto malformed=frontend::parse(invalid,"shift.lsyn");
    auto check_error=[&](auto&& compile) {
        try {compile();}
        catch (const Diagnostic& d) {
            check(d.code=="E_TYPE" && !d.related.empty() && d.related.back().span.begin==invalid.find("identity(n)"),
                 "replayed specialization demand reports its relocated lambda call");
            return;
        }
        throw std::runtime_error("expected invalid concrete specialization");
    };
    check_error([&]{session.compile(malformed);});
    check_error([&]{hir::compile(malformed);});
}

void initializer_queries() {
    CompilerSession session;
    auto parse=[](std::string value) {
        return frontend::parse("struct Box:\n    n: Int"+value+
            "\nfunction read() -> Int:\n    return Box().n\nfunction explicit_value() -> Int:\n    return Box(9).n\n","fields.lsyn");
    };
    auto original=session.compile(parse(" = 1"));
    auto changed=parse(" = 2");
    auto warm=session.compile(changed);
    check(warm.module.get()==hir::compile(changed).get(),"field default change matches cold build");
    check(interpret(original.module,"read").str()=="1" && interpret(warm.module,"read").str()=="2",
          "updated initializer does not mutate prior snapshot");
    check(event(warm.report,"read").reason==QueryReason::Reused &&
          event(warm.report,"explicit_value").reason==QueryReason::Reused,"initializer edit preserves constructor callers");
    rejects("E_ARGUMENT",[&]{session.compile(parse(""));});
    auto restored=session.compile(parse(" = 3"));
    check(interpret(restored.module,"read").str()=="3","default restored after missing argument error");

    {
        CompilerSession tables;
        auto program=[](std::string initial) {
            std::string source="struct Row:\n    id: Int\n    value: Int = "+initial+
                "\n    copy: Int = value\nfunction rows() -> List[Row]:\n    return [";
            for (int i=0;i<256;++i) {
                if (i) source+=", ";
                source+="Row(5)";
            }
            return frontend::parse(source+"]\nfunction one() -> Int:\n    return Row(5).copy\n","table.lsyn");
        };
        auto first=tables.compile(program("1"));
        auto& code=first.module.function("rows").blocks.front().instructions;
        check(code.size()==1 && code.front().op==Op::Constant,"literal and dependent defaults pack together");
        for (auto [initial,expected]:{std::pair{"2","2"},{"id","5"},{"id + 3","8"},{"4","4"}}) {
            auto change=program(initial);
            auto update=tables.compile(change);
            check(update.module.get()==hir::compile(change).get(),"updated table matches fresh compilation");
            check(event(update.report,"rows").reason==QueryReason::DependencyChanged,
                  "packed table notices changed initializer");
            const bool signature_changed=std::string_view(initial)=="id" || std::string_view(initial)=="4";
            check(event(update.report,"one").reason==(signature_changed?QueryReason::DependencyChanged:QueryReason::Reused),
                  "ordinary caller only depends on the helper signature");
            check(interpret(update.module,"rows").items()[255].elements[2].str()==expected,
                  "updated table uses latest default");
        }
        check(interpret(first.module,"rows").items()[0].elements[2].str()=="1","old packed snapshot is unchanged");
    }

    auto arguments=[](std::string value) {
        return frontend::parse("function choose(x: Int, y: Int, z: Int"+value+") -> Int:\n    return z\n"
            "function omitted() -> Int:\n    return choose(y = 3, x = 7)\n"
            "function supplied() -> Int:\n    return choose(3, 7, 9)\n","defaults.lsyn");
    };
    auto first=session.compile(arguments(" = x + 1"));
    auto second=session.compile(arguments(" = x + 2"));
    check(interpret(first.module,"omitted").str()=="8" && interpret(second.module,"omitted").str()=="9",
          "default edit leaves old snapshot unchanged");
    check(event(second.report,"omitted").reason==QueryReason::Reused &&
          event(second.report,"supplied").reason==QueryReason::Reused,"default edit reuses callers");
    auto rebound=arguments(" = y + 2");
    auto third=session.compile(rebound);
    check(interpret(third.module,"omitted").str()=="5" && third.module.get()==hir::compile(rebound).get(),
          "changing the parameter read by a default rebinds the caller");
    rejects("E_ARGUMENT",[&]{session.compile(arguments(""));});
    check(interpret(session.compile(arguments(" = x").functions).module,"omitted").str()=="7",
          "definition-only API resolves defaults");

    auto inputs=[](std::string field) {
        return frontend::parse("struct Point:\n    x: Int\n    y: Int\n    z: Int = "+field+
            "\nfunction projection() -> Int:\n    return Point(y = 7, x = 4).z\n","point.lsyn");
    };
    auto x=session.compile(inputs("x"));
    auto other=inputs("y");
    auto y=session.compile(other);
    check(interpret(x.module,"projection").str()=="4" && interpret(y.module,"projection").str()=="7",
          "same-type initializer input changed order");
    check(y.module.get()==hir::compile(other).get(),"field dependency rebinding matches cold build");
}

void visibility_queries() {
    CompilerSession session;
    auto model=frontend::parse("struct Box:\n    value: Int = 7\n","model.lsyn");
    model.functions=frontend::parse("function read() -> Int:\n    return Box().value\n","consumer.lsyn").functions;
    auto before=session.compile(model);
    check(interpret(before.module,"read").str()=="7","public projection");
    model.structures[0].fields[0].module_only=true;
    rejects("E_VISIBILITY",[&]{session.compile(model);});
    model.structures[0].fields[0].module_only=false;
    check(session.compile(model).module.get()==before.module.get(),"restoring field visibility");

    model.functions=frontend::parse(R"LANG(function unpack(box: Box) -> Int:
    val Box(value) = box
    return value
)LANG","consumer.lsyn").functions;
    auto unpacked=session.compile(model);
    check(session.compile(model).report.misses==0,"warm struct binding");
    model.structures[0].fields[0].module_only=true;
    rejects("E_VISIBILITY",[&]{session.compile(model);});
    model.structures[0].fields[0].module_only=false;
    auto& constructor=model.functions.front().body.front().pattern->constructor;
    constructor="Bag";
    rejects("E_PATTERN",[&]{session.compile(model);});
    constructor="Box";
    check(session.compile(model).module.get()==unpacked.module.get(),"restoring struct binding");

    auto pair=frontend::parse(R"LANG(struct Pair:
    left: Int
    right: Int
function select() -> Int:
    val Pair(right = r, left = l) = Pair(left = 3, right = 7)
    return l * 10 + r
)LANG","pair.lsyn");
    auto verify=[&](const std::string& value) {
        auto result=session.compile(pair);
        check(result.module.get()==hir::compile(pair).get(),"named binding matches cold compile");
        check(interpret(result.module,"select").str()==value,"named binding respects field layout");
        check(session.compile(pair).report.misses==0,"warm named binding");
    };
    verify("37");
    auto& fields=pair.structures.front().fields;
    std::swap(fields[0],fields[1]);
    verify("37");
    auto& labels=pair.functions.front().body.front().pattern->labels;
    std::swap(labels[0],labels[1]);
    verify("73");
    labels[0]=labels[1];
    rejects("E_PATTERN",[&]{session.compile(pair);});
}

void chain_queries() {
    CompilerSession session;
    auto source=[](char op) {
        return std::string("function main() -> Int:\n    return 40 + 3 ")+op+" 1 + 2\n";
    };
    for (char op:{'+','-','+'}) {
        auto ast=frontend::parse(source(op),"chain.lsyn",frontend::local_input);
        auto cold=session.compile(ast);
        check(cold.report.misses==1,"operator change invalidates chain");
        check(session.compile(ast).report.hits==1,"chain reuse");
        // The bounded parser still builds a binary tree for this expression.
        auto tree=frontend::parse(source(op),"chain.lsyn");
        check(cold.module.get()==hir::compile(tree).get(),"chain changes MIR or source spans");
    }
}

void entry_queries() {
    CompilerSession session;
    auto ast=frontend::parse("@entry\nfunction launch():\n    pass\nfunction other():\n    pass\n","entry.lsyn");
    auto first=session.compile(ast);
    check(first.module.entrypoint().name=="launch","cold entry metadata");
    auto warm=session.compile(ast);
    check(warm.report.hits==2 && warm.module.entrypoint().name=="launch","warm entry metadata");
    ast.functions[1].entry_attribute=ast.functions[0].entry_attribute;
    rejects("E_ENTRY",[&]{session.compile(ast);});
    ast.functions[0].entry_attribute.reset();
    auto changed=session.compile(ast);
    check(changed.module.entrypoint().name=="other" && changed.module.get()==hir::compile(ast).get(),"entry change invalidates cache");
}

}
int main() {
    try {
        bool_copy_queries(); queries(); budgets(); marker_edits(); packed_instructions(); packed_type_queries(); deferred_result_queries(); compact_queries(); tuple_queries(); named_product_queries(); enum_queries(); generic_queries(); shared_argument_queries(); type_argument_keys(); nested_type_keys(); generic_function_queries(); interface_queries(); repeated_interface_queries(); shared_interface_queries(); parameterized_interface_queries(); contract_queries(); refinement_queries(); checked_conversion_queries(); checked_construction_queries(); blob_queries(); sequence_queries(); array_queries(); indexed_assignment_queries(); for_queries(); iterator_queries(); access_queries(); defer_queries(); resource_queries(); copy_policy_queries(); take_queries(); effect_queries(); callback_replay_queries(); initializer_peer_lambda_queries(); generic_peer_lambda_queries(); collection_peer_lambda_queries(); peer_lambda_queries(); match_lambda_queries(); assignment_lambda_queries(); aggregate_lambda_queries(); nested_contextual_lambda_queries(); contextual_lambda_queries(); chained_lambda_queries(); iterable_lambda_queries(); passed_lambda_queries(); nested_lambda_queries(); local_callee_queries(); sibling_queries(); returned_function_queries(); checked_constructor_queries(); returned_constructor_queries(); returned_collection_queries(); returned_product_queries(); returned_parameter_queries(); variant_lambda_queries(); constructor_lambda_queries(); struct_binding_queries(); tuple_binding_queries(); match_binding_queries(); assignment_sequence_queries(); intervening_lambda_queries(); reverse_lambda_queries(); composed_lambda_queries(); producer_lambda_queries(); lambda_call_queries(); typed_lambda_queries(); inferred_thunk_queries(); callable_queries(); closure_queries(); entry_queries(); console_queries(); script_queries();
        chain_queries(); module_queries(); visibility_queries(); shifted_queries(); initializer_queries();
        std::cout<<"Queries: "<<checks<<" checks, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr<<"FAILED: "<<e.what()<<'\n';
        return 1;
    }
}
