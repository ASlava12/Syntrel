#include "iteration_site.hpp"
#include "core_iteration.hpp"

namespace lang::hir {
namespace {
const Span core{detail::iteration_file,0,0};
Type named(std::string n,std::vector<Type> args={}) {return Type::named(std::move(n),std::move(args));}
Type option(Type t) {return named("Option",{std::move(t)});}
Type range() {return named("Range",{named("T"),named("S")});}
Expr name(std::string n) {return {ExprKind::Name,{},std::move(n),{},core};}
Expr field(std::string n) {return {ExprKind::Field,{name("self")},std::move(n),{},core};}
Expr call(std::string n,std::vector<Expr> args) {return {ExprKind::Call,std::move(args),std::move(n),{},core};}
Expr zero() {return {ExprKind::Literal,{},{},Value::big_integer(llvm::APInt(1,0)),core};}
Expr binary(ExprKind kind,Expr a,Expr b) {return {kind,{std::move(a),std::move(b)},{},{},core};}
Stmt ret(Expr e) {return {StmtKind::Return,{},{},{std::move(e)},{},{},core};}
Stmt require_nonzero(Expr step) {
    Stmt out{StmtKind::Assert,{},{},{binary(ExprKind::NotEqual,std::move(step),zero())},{},{},core};
    out.diagnostic=detail::range_step_message;return out;
}
Stmt iff(Expr condition,std::vector<Stmt> yes,std::vector<Stmt> no={}) {
    return {StmtKind::If,{},{},{std::move(condition)},std::move(yes),std::move(no),core};
}
Expr pair(Expr left,Expr right) {return {ExprKind::Tuple,{std::move(left),std::move(right)},{},{},core};}
Expr one() {return {ExprKind::Literal,{},{},Value::integer(Type::natural(64),llvm::APInt(64,1)),core};}
Stmt let(std::string n,Expr e) {return {StmtKind::Val,std::move(n),{},{std::move(e)},{},{},core};}
FieldDefinition internal(std::string n,Type t) {return {std::move(n),std::move(t),false,core,{},{},true};}
void cursors(Program& program) {
    auto u64=Type::natural(64);
    auto item=named("T");
    auto source=named("S");
    const std::vector<GenericParameter> params{{"S",core},{"T",core}};
    auto add=[&](std::string type,std::vector<FieldDefinition> fields,Type element,std::vector<Stmt> body) {
        program.structures.push_back({type,std::move(fields),core,params});
        Definition next{"next",{{"self",named("Self"),core}},
            option(Type::tuple({element,named("Self")})),std::move(body),core};
        program.method_groups.push_back({named(type,{source,item}),InterfaceRef{"Iterator",core,{element}},
            {std::move(next)},core,params});
    };
    // Only the core can construct cursors. The end check discharges the
    // remaining aggregate obligation after all elements have been delivered.
    auto read=let("",call("<core:read>",{field("source"),field("position")}));
    read.pattern=BindingPattern{"",{{"value",{},core},{"after",{},core}},core};
    auto successor=call("SequenceCursor",{field("source"),name("after")});
    successor.specialization={source,item};
    add("SequenceCursor",{internal("source",source),internal("position",u64)},item,{
        iff(binary(ExprKind::GreaterEqual,field("position"),call("<core:length>",{field("source")})),
            {{StmtKind::Ignore,{},{},{name("self")},{},{},core},ret(name("None"))}),
        std::move(read),ret(call("Some",{pair(name("value"),std::move(successor))}))
    });

    auto capture=[](std::string n)->MatchPattern {
        return {PatternKind::Capture,std::move(n),{},{},{},{},false,false,core};
    };
    MatchPattern payload{PatternKind::Tuple,"",{},{capture("value"),capture("after")},{},{},false,false,core};
    MatchPattern some{PatternKind::Constructor,"Some",{},{std::move(payload)},{""},{core},false,true,core};
    MatchPattern none{PatternKind::Constructor,"None",{},{},{},{},false,false,core};
    Expr next{ExprKind::MemberCall,{field("cursor")},"next",{},core};
    Stmt step{StmtKind::Match,{},{},{std::move(next)},{},{},core};
    auto rest=call("NumberedCursor",{name("after"),name("index"),one()});
    rest.specialization={source,item};
    step.cases.push_back({std::move(none),{},{ret(name("None"))},core});
    step.cases.push_back({std::move(some),{},{
        let("index",binary(ExprKind::Add,field("index"),field("step"))),
        ret(call("Some",{pair(pair(name("index"),name("value")),std::move(rest))}))
    },core});
    add("NumberedCursor",{internal("cursor",source),internal("index",u64),internal("step",u64)},
        Type::tuple({u64,item}),{std::move(step)});
}
// A single pull follows the same delayed increment as a numbered loop.
// Update the caller's slots only when next() actually returns an item.
Definition numbered_next() {
    auto u64=Type::natural(64);
    auto item=named("T");
    auto source=named("S");
    Expr next{ExprKind::MemberCall,{name("source")},"next",{},core};
    Stmt step{StmtKind::Match,{},{},{std::move(next)},{},{},core};
    MatchPattern capture{PatternKind::Capture,"value",{},{},{},{},false,false,core};
    MatchPattern some{PatternKind::Constructor,"Some",{},{capture},{""},{core},false,true,core};
    MatchPattern none{PatternKind::Constructor,"None",{},{},{},{},false,false,core};
    step.cases.push_back({std::move(none),{},{ret(name("None"))},core});
    Expr pair{ExprKind::Tuple,{name("index"),name("value")},{},{},core};
    step.cases.push_back({std::move(some),{},{
        {StmtKind::AddAssign,"index",{},{name("step")},{},{},core},
        {StmtKind::Assign,"step",{},{one()},{},{},core},
        ret(call("Some",{std::move(pair)}))
    },core});
    return {detail::numbered_next_name,{{"source",source,core,ParameterMode::Inout},
        {"index",u64,core,ParameterMode::Inout},{"step",u64,core,ParameterMode::Inout}},
        option(Type::tuple({u64,item})),{std::move(step)},core,
        {{"S",core,{{"Input",core,{item}}}},{"T",core}}};
}
Program build() {
    Program program;
    program.interfaces.push_back({"Context",{},{
        {"provide",{{"self",named("Self"),core,ParameterMode::Borrow}},named("Value"),{},core},
        {"close",{{"self",named("Self"),core,ParameterMode::Take}},Type::unit(),{},core}
    },core,{{"Value",core}}});
    program.interfaces.push_back({"FallibleContext",{},{
        {"provide",{{"self",named("Self"),core,ParameterMode::Borrow}},named("Value"),{},core},
        {"close",{{"self",named("Self"),core,ParameterMode::Take}},named("Result",{Type::unit(),named("Error")}),{},core}
    },core,{{"Value",core},{"Error",core}}});
    program.interfaces.push_back({"Input",{},{{"next",{{"self",named("Self"),core,ParameterMode::Inout}},
        option(named("Item")),{},core}},core,{{"Item",core}}});
    program.interfaces.push_back({"Iterator",{},{{"next",{{"self",named("Self"),core}},
        option(Type::tuple({named("Item"),named("Self")})),{},core}},core,{{"Item",core}}});
    program.interfaces.push_back({"Iterable",{},{{"iter",{{"self",named("Self"),core}},
        named("Cursor"),{},core}},core,{{"Cursor",core}}});
    program.structures.push_back({"Enumerated",{{"source",named("S"),false,core},
        {"start",Type::natural(64),false,core}},core,{{"S",core}}});
    const std::vector<GenericParameter> parameters{{"T",core},{"S",core}};
    program.structures.push_back({"Range",{{"current",named("T"),false,core},{"stop",named("T"),false,core},
        {"step",named("S"),false,core}},core,parameters});
    // Endpoints and stride each infer an exact integer type. Default stride
    // is injected by the resolver as UInt[1], including for Int[1] endpoints.
    Definition factory{"range",{{"start",named("T"),core},{"stop",named("T"),core},{"step",named("S"),core}},
        range(),{require_nonzero(name("step")),ret(call("Range",{name("start"),name("stop"),name("step")}))},core,parameters};
    program.functions.push_back(std::move(factory));
    auto next_value=call("<core:range_advance>",{field("current"),field("stop"),field("step")});
    auto successor=call("Range",{std::move(next_value),field("stop"),field("step")});
    Expr pair{ExprKind::Tuple,{field("current"),std::move(successor)},{},{},core};
    Definition next{"next",{{"self",named("Self"),core}},option(Type::tuple({named("T"),named("Self")})),{
        require_nonzero(field("step")),
        iff(binary(ExprKind::Greater,field("step"),zero()),
            {iff(binary(ExprKind::GreaterEqual,field("current"),field("stop")),{ret(name("None"))})},
            {iff(binary(ExprKind::LessEqual,field("current"),field("stop")),{ret(name("None"))})}),
        ret(call("Some",{std::move(pair)}))
    },core};
    program.method_groups.push_back({range(),InterfaceRef{"Iterator",core,{named("T")}},
        {std::move(next)},core,parameters});
    program.functions.push_back(numbered_next());
    cursors(program);
    return program;
}
}
// A SequenceCursor position is an element index except for UTF-8 Text.
// Never skip the ordinary must-use check for discarded Result payloads.
std::optional<Definition> indexed_skip_prefix(const Definition& pattern,const Type& cursor) {
    if (pattern.span.file!="<std.iter>" || pattern.name!="std::iter::skip_prefix" ||
        pattern.parameters.size()!=2 || pattern.generic_parameters.size()!=2 ||
        cursor.kind!=TypeKind::Struct ||
        cursor.type_arguments.size()!=2 || cursor.contains_result()) return {};
    auto project=[&](std::string member) {
        return Expr{ExprKind::Field,{name(pattern.parameters[0].name)},std::move(member),{},core};
    };
    auto count=name(pattern.parameters[1].name);
    if (cursor.nominal=="Range") {
        // An exhausted cursor and None both end SkipCursor.next immediately.
        auto current=call("<core:range_advance>",{project("current"),project("stop"),project("step"),count});
        auto after=call("Range",{std::move(current),project("stop"),project("step")});
        auto result=pattern;
        result.body={ret(call("Some",{std::move(after)}))};
        return result;
    }
    const auto& source=cursor.type_arguments[0];
    if (cursor.nominal!="SequenceCursor" || (!source.is_collection() && source!=Type::bytes())) return {};
    auto after=call("SequenceCursor",{project("source"),binary(ExprKind::Add,project("position"),count)});
    after.specialization=cursor.type_arguments;
    auto result=pattern;
    // Preserve the fallback's Some(end_cursor) when the prefix fits exactly.
    // Test the difference before addition, including for UINT64_MAX.
    result.body={
        let("length",call("<core:length>",{project("source")})),
        iff(binary(ExprKind::Greater,project("position"),name("length")),{ret(name("None"))}),
        iff(binary(ExprKind::Greater,count,binary(ExprKind::Sub,name("length"),project("position"))),
            {ret(name("None"))}),
        ret(call("Some",{std::move(after)}))
    };
    return result;
}
const Program& core_iteration_program() {
    static const Program program=build();return program;
}
}
