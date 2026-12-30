#include "lang/frontend.hpp"
#include "../src/prove_header.hpp"
#include "../src/callback_effects.hpp"
#include "lang/interpreter.hpp"
#include "lang/native.hpp"
#include "lang/numeric.hpp"
#include <functional>
#include <iostream>
#include <set>

using namespace lang;
namespace {
std::size_t checks{};
void check(bool ok,std::string_view reason) {
    ++checks;
    if (!ok) throw std::runtime_error(std::string(reason));
}
void rejects(std::string_view code,const std::function<void()>& fn) {
    ++checks;
    try { fn(); }
    catch (const Diagnostic& d) {
        if (d.code==code) return;
        throw std::runtime_error("expected "+std::string(code)+", got "+d.code+": "+d.what());
    }
    throw std::runtime_error("missing diagnostic "+std::string(code));
}
VerifiedModule compile(std::string_view text,frontend::Limits limits={}) {
    return hir::compile(frontend::parse(text,"source.lsyn",limits),{limits.numeric,limits.nesting});
}
Value integer(std::string_view text) { return numeric::parse_integer(text); }
Value run(std::string_view text,std::vector<Value> args={}) {
    return interpret(compile(text),"main",args);
}
void header_origins() {
    auto program=frontend::parse(R"(@derive(BinaryHeader)
struct Info:
    @length(UInt[8])
    title: Text

@derive(BinaryHeader)
struct Frame:
    kind: UInt[8]
    info: Info
)","fields.lsyn",{});
    const auto title=program.structures.at(0).fields.at(0).span;
    const auto frame=program.structures.at(1).span;
    auto plan=prepare_header_proof(program,"Frame","Frame",{});
    check(plan.has_value(),"nested proof plan");
    bool text=false,layout=false,length=false;
    Diagnostic failed("E_PROOF_UNKNOWN","unresolved",{"generated",11,12});
    for (const auto& item:plan->obligations) {
        auto error=item.failure(failed);
        if (item.label.starts_with("invalid UTF-8") || item.label.ends_with("length overflow")) {
            check(error.code==failed.code && error.span==title &&
                  std::string_view(error.what()).starts_with("Frame.info.title: "),"nested field origin");
            if (item.label.starts_with("invalid UTF-8")) text=true;
            else length=true;
        }
        if (item.label=="wire layout") {
            check(error.span==frame && item.origin.path.empty(),"layout must not blame the last field");
            layout=true;
        }
    }
    check(text && length && layout,"missing diagnostic cases");
}

void record_fold() {
    auto original=compile(R"(enum Value:
    Flag
    Other(data: Bytes)
@derive(BinaryHeader)
struct Entry:
    tag: UInt[8]
    @switch(tag, 1: Flag, _: Other)
    @length(UInt[8])
    value: Value
@derive(BinaryHeader)
struct Table:
    @rest
    rows: List[Entry]
)");
    std::function<void(const VerifiedModule&)> verify=[](const VerifiedModule& m) {
        header_fold::reader(m.function("scan_Table"),m.function("scan_Entry"),nullptr);
        header_fold::writer(m.function("encode_Table"),m.function("encode_Entry"),nullptr);
    };
    verify(original);
    // Each mutant is well typed. Verification must reject the semantics
    // of the changed induction step, not just malformed MIR.
    auto mutant=[&](std::string name,auto edit) {
        auto module=original.get();
        for (auto& f:module.functions) if (f.name==name)
            for (auto& b:f.blocks) for (auto& inst:b.instructions)
                if (edit(inst)) {
                    auto changed=VerifiedModule::verify(std::move(module));
                    rejects("E_PROOF_UNKNOWN",[&]{verify(changed);});
                    return;
                }
        check(false,"missing record fold mutation site");
    };
    mutant("scan_Table",[](Instruction& inst){
        if (inst.op!=Op::Call || inst.callee!="scan_Entry") return false;
        std::swap(inst.operands[1],inst.operands[2]);
        return true;
    });
    mutant("scan_Table",[](Instruction& inst){
        if (inst.op!=Op::LessEqual) return false;
        inst.op=Op::Less;
        return true;
    });
    mutant("scan_Table",[](Instruction& inst){
        if (inst.op!=Op::MakeVariant || inst.index!=4) return false;
        inst.index=2;
        return true;
    });
    mutant("encode_Table",[](Instruction& inst){
        if (inst.op!=Op::Constant || !inst.literal->type.is_integer() || inst.literal->bits!=1) return false;
        inst.literal->bits=0;
        return true;
    });
    mutant("encode_Table",[](Instruction& inst){
        if (inst.op!=Op::Less) return false;
        inst.op=Op::LessEqual;
        return true;
    });
    original=compile(R"(@derive(BinaryHeader)
struct Field:
    @extended(4, 13, UInt[8], UInt[16], offset)
    delta: UInt[32]
    @extended(4, 13, UInt[8], UInt[16], offset)
    size: UInt[64]
    @length(size)
    value: Bytes

# RFC 8323 §4.2, base tokens (no extended token negotiation).
@derive(BinaryHeader)
struct Packet:
    length: UInt[4]
    tkl: UInt[4]
    code: UInt[8]
    @length(tkl)
    token: Bytes
    @until(0xff)
    fields: List[Field]
    @rest
    payload: Bytes

)");
    verify=[](const VerifiedModule& m) {
        header_fold::reader(m.function("scan_Packet"),m.function("scan_Field"),nullptr,255);
        header_fold::writer(m.function("encode_Packet"),m.function("encode_Field"),nullptr,255);
    };
    verify(original);
    // Both altered nibbles still fit UInt[4]. The packet proof must
    // distinguish exact conversion from extraction of the correct bits.
    mutant("scan_Packet",[](Instruction& inst){
        if (inst.op!=Op::Constant || !inst.literal->type.is_integer() || inst.literal->bits!=4) return false;
        inst.literal->bits=5;
        return true;
    });
    mutant("scan_Packet",[](Instruction& inst){
        if (inst.op!=Op::Constant || inst.literal->type!=Type::natural(8) || inst.literal->bits!=15) return false;
        inst.literal->bits=14;
        return true;
    });
    for (auto name:{"scan_Packet","encode_Packet"})
        mutant(name,[](Instruction& inst){
            if (inst.op!=Op::Constant || inst.literal->type!=Type::natural(8) || inst.literal->bits!=255) return false;
            inst.literal->bits=254;
            return true;
        });
    mutant("scan_Packet",[](Instruction& inst){
        if (inst.op!=Op::Equal) return false;
        inst.op=Op::NotEqual;
        return true;
    });
    mutant("encode_Packet",[](Instruction& inst){
        if (inst.op!=Op::List || inst.operands.size()!=5) return false;
        std::swap(inst.operands[2],inst.operands[4]);
        return true;
    });
}

void source() {
    {
        auto rows=[](std::string_view item) {
            std::string source="function main() -> List[(Int, (Int, Text))]:\n    return [";
            for (int i=0;i<256;++i) {
                if (i) source+=", ";
                source+=item;
            }
            return source+"]\n";
        };
        auto packed=compile(rows(R"((128, (-128, "x")))"));
        const auto& code=packed.function("main").blocks.front().instructions;
        check(code.size()==1 && code.front().op==Op::Constant &&
              code.front().literal->items().size()==256,"pack nested tuple rows into one constant");
        std::string records="struct Interval:\n    low: Int\n    high: Int\n    invariant low <= high\n"
                            "function intervals() -> List[Interval]:\n    return [";
        for (int i=0;i<256;++i) {
            if (i) records+=", ";
            records+="Interval(high = 9, low = 1)";
        }
        auto named=compile(records+"]\n");
        const auto& init=named.function("intervals").blocks.front().instructions;
        check(init.size()==1 && init.front().op==Op::Constant &&
              init.front().literal->items().front().elements[0]==integer("1"),
              "pack valid named products in declaration order");
        std::string nested="function matrix() -> List[List[Int]]:\n    return [";
        for (int i=0;i<256;++i) {
            if (i) nested+=", ";
            nested+=i%2?"[1, 2]":"[]";
        }
        auto table=compile(nested+"]\n");
        const auto& packed_rows=table.function("matrix").blocks.front().instructions;
        check(packed_rows.size()==1 && packed_rows.front().op==Op::Constant &&
              packed_rows.front().literal->items()[1].items()[1]==integer("2"),
              "pack ragged lists into one constant");
        std::string choices="function choices() -> List[Option[Int]]:\n    return [";
        for (int i=0;i<256;++i) {
            if (i) choices+=", ";
            choices+=i%2?"Some(5)":"None";
        }
        auto variants=compile(choices+"]\n");
        const auto& tags=variants.function("choices").blocks.front().instructions;
        check(tags.size()==1 && tags.front().op==Op::Constant &&
              tags.front().literal->items()[0].elements.empty() &&
              tags.front().literal->items()[1].elements.at(0)==integer("5"),
              "pack both empty and populated enum variants into one constant");
        std::string mixed="function table(value: Int) -> List[Int]:\n    return [";
        for (int i=0;i<256;++i) {
            if (i) mixed+=", ";
            mixed+=i==128?"value":"0";
        }
        auto partial=compile(mixed+"]\n");
        const auto& constructor=partial.function("table").blocks.front().instructions.back();
        check(constructor.op==Op::List && constructor.index==256 && constructor.operands.size()==3,
              "mixed list packs a prefix and suffix around a dynamic value");
        check(interpret(partial,"table",{integer("9")}).items()[128]==integer("9"),
              "mixed list preserves the dynamic element position");
        ExecutionLimits narrow;
        narrow.bigint_bits=8;
        rejects("E_LIMIT",[&]{interpret(packed,"main",{},narrow);});
        // -128 fits eight signed bits, but evaluating its operand 128 requires nine.
        auto signed_rows=compile(rows(R"((0, (-128, "x")))"));
        rejects("E_LIMIT",[&]{interpret(signed_rows,"main",{},narrow);});
        narrow.bigint_bits=9;
        check(interpret(signed_rows,"main",{},narrow).items().size()==256,"preserve signed operand budget");
    }

    {
        std::vector<std::string> locals;
        std::vector<std::size_t> readers;
        check(frontend::completion_site("with val (a, (_, b)) = Trace():\n    with val c = Trace():\n        c.",locals,readers,{})
              && locals==std::vector<std::string>{"a","b","c"} && readers.empty(),"context bindings in completion");
    }
    {
        std::vector<std::string> locals{"outer"};
        std::vector<std::size_t> readers;
        std::string broken;
        for (int i=0;i<1000;++i) broken+="with val ";
        check(frontend::completion_site(broken+"name:\n    name.",locals,readers,{})
              && locals==std::vector<std::string>{"outer"} && readers.empty(),
              "incomplete with patterns do not create phantom bindings");
        check(frontend::completion_site("with val (a, par",locals,readers,{})
              && locals==std::vector<std::string>{"outer"},"cursor in unfinished with pattern");
        check(frontend::completion_site("with val input = stdin.lines():\n    input.",locals,readers,{})
              && locals==std::vector<std::string>{"outer","input"} && readers==std::vector<std::size_t>{1},
              "complete with pattern still binds reader");
    }
    constexpr std::string_view program=R"LANG(
# comment
function multiply(a: Int,
                  b: Int,) -> Int:
    return a * b

function main(n: Int) -> Int:
    var result = 1
    var remaining = n
    while remaining > 1:
        result = multiply(
            result,
            remaining,
        )
        remaining -= 1

    return result
)LANG";
    check(run(program,{integer("30")}).str()=="265252859812191058636308480000000","source factorial");
    auto crlf=std::string();
    for (char c : program) { if (c=='\n') crlf+='\r'; crlf+=c; }
    check(run(crlf,{integer("10")}).str()=="3628800","CRLF and continuations");
    check(run("function main() -> Int:\n    return 0xFF + 0b10 + 0o7").str()=="264","radix and virtual EOF");
    check(run("function main() -> Int:\n    return 2 + 3 * 4\n").str()=="14","precedence");
    check(run("function main() -> Bool:\n    return not 1 == 2 and true\n")==Value::boolean(true),"logical precedence");
    check(run("function main() -> Int:\n    return ((1 + 2) << 3) | 2\n").str()=="26","explicit grouping");
    check(run("function main() -> Int:\n    return -5 // 2\n").str()=="-3","floor division");
    check(run("function main() -> Int:\n    return +123\n").str()=="123","unary plus");
    check(run("function main() -> Int[8]:\n    return -128 as Int[8]\n").str()=="-128","literal signed as boundary");
    check(run("function main() -> Wrapping[UInt[8]]:\n    var x = 255 as Wrapping[UInt[8]]\n    x += 1 as Wrapping[UInt[8]]\n    return x\n").str()=="0","wrapping source");
    check(run(R"LANG(function main(x: Int) -> Int:
    if x < 0:
        return -x
    elif x == 0:
        return 1
    else:
        do:
            val x = 10
            ignore x
        return x
)LANG",{integer("-11")}).str()=="11","elif source");
    check(run("function main():\n    pass\n")==Value::unit(),"pass Unit");
}
void repl_input() {
    auto parse=[](std::string_view text){return frontend::parse_cell(text,"<repl>");};
    auto local=[](std::string_view text){return frontend::parse_cell(text,"<repl>",frontend::local_input);};
    const std::string opens(10000,'('),closes(10000,')');
    check(!local(opens+"\n").complete,"unclosed group can continue on another line");
    check(local(opens+"\n42\n"+closes+"\n").complete,"completed group collapses");
    check(!local("function id(x: "+opens+"\n").complete,"grouped parameter type can continue");
    check(local("function id(x: "+opens+"\nInt"+closes+") -> Int:\n    return x\n").complete,
          "completed parameter type collapses");
    rejects("E_SYNTAX",[&]{local(opens+"\n42]\n");});
    rejects("E_LIMIT",[&]{parse(opens+"\n");});
    {
        auto cell=parse("val f = (a, _, b) => (a => a + b, a, b, retained)\n");
        check(cell.complete && cell.indexed && cell.identifiers.contains("f") &&
              cell.identifiers.contains("retained") && !cell.identifiers.contains("a") &&
              !cell.identifiers.contains("b"),"nested lambda does not end outer parameter scope");
        const std::string source="val x = (1 |> (x => x)) + x + (2 |> (x => x))\n";
        cell=parse(source);
        check(cell.identifiers.at("x")==source.find("+ x +")+2,
              "last free use between two shadowing lambdas");
        cell=parse("val fn = n => f\"{n} {outside}\"\n");
        check(!cell.identifiers.contains("n") && cell.identifiers.contains("outside"),
              "lambda scope includes interpolation expressions");
    }
    check(!parse("val x = 1\n    |>\n").complete,"leading pipe expects a stage");
    check(parse("val x = 1\n    |> inc\n").complete,"complete leading stage");
    rejects("E_SYNTAX",[&]{parse("val x = 1\n|> inc\n");});
    for (auto text:{"val answer = 1 +\n","val answer = 1 + # more\n\n","value.\n","val a =\n",
                   "xs[\n","xs[row[0]\n","function f():\n    xs[0][\n","xs[\"\"\"open\n",
                   "val x = if true:\n    1\n","val x = if false:\n    1\nelif true:\n    2\n",
                   "function f():\n","val answer = (\n","@entry\n",
                   "function f():\n    effects []\n","if true:\n    if true:\n",
                   "val text = \"\"\"one\n\n","f\"\"\"view {1}\n"})
        check(!parse(text).complete,text);
    for (auto text:{"val answer = 1 +\n    2\n","value\n    .method()\n","val answer = if true:\n    1\nelse:\n    2\n","val answer = 42\n","val answer = (\n    42)\n",
                   "val text = \"\"\"one\n\ntwo\"\"\"\n","f\"\"\"view {1}\n\"\"\"\n",
                   "if true:\n    pass\n","function f():\n    effects []\n    pass\n"})
        check(parse(text).complete,text);
    for (auto text:{"val x = if true:\n    1\nval y = 2\n","val answer = 1 +\n2\n","val answer = (1 + *\n","val answer = (1]\n",
                   "f\"\"\"view {1\n","function f():\nval answer = (\n","val answer = \"open\n"})
        rejects("E_SYNTAX",[&]{parse(text);});
}
void negatives() {
    const std::vector<std::pair<std::string_view,std::string_view>> cases={
        {"E_SYNTAX","    function main():\n        pass\n"},
        {"E_SYNTAX","function main():\n  pass\n"},
        {"E_SYNTAX","function main():\n        pass\n"},
        {"E_SYNTAX","function main():\n\tpass\n"},
        {"E_SYNTAX","function main():\r    pass\n"},
        {"E_SYNTAX","function main(): pass\n"},
        {"E_SYNTAX","function main():\n# empty\n"},
        {"E_SYNTAX","function main():\n    val x = (1]\n"},
        {"E_SYNTAX","function main():\n    val x = (1\n"},
        {"E_SYNTAX","function main():\n    val while = 1\n"},
        {"E_SYNTAX","function main():\n    val _ = 1\n    ignore _\n"},
        {"E_SYNTAX","function main():\n    var x = 1\n    x++\n"},
        {"E_LITERAL","function main():\n    val x = 01\n"},
        {"E_LITERAL","function main():\n    val x = 1in\n"},
        {"E_SYNTAX","function main() -> Bool:\n    return 1 < 2 < 3\n"},
        {"E_SYNTAX","function main() -> Int:\n    return 1 + 2 << 3\n"},
        {"E_SYNTAX","function main() -> Int:\n    return 1 | 2 & 3\n"},
        {"E_SYNTAX","function main() -> Bool:\n    return 1 & 2 == 0\n"},
        {"E_SYNTAX","function main() -> Int:\n    return 1 as Int as Int\n"},
        {"E_UNSUPPORTED","@unknown\nfunction main():\n    pass\n"},
        {"E_INTERFACE","extend Float[64]:\n    function to_text(self: Self) -> Text:\n        return \"x\"\n"},
        {"E_INTERFACE","extend Text:\n    function parse_float(self: Self) -> Unit:\n        pass\n"},
        {"E_UNSUPPORTED","function main(x: Float):\n    pass\n"},
        {"E_TYPE","function main() -> Int:\n    if 1:\n        return 1\n    return 0\n"},
        {"E_LITERAL","function main() -> Int[8]:\n    return 128\n"},
        {"E_CONVERSION","function main() -> Int[8]:\n    return 128 as Int[8]\n"},
        {"E_TYPE","function main() -> Int:\n    return true + 1\n"},
        {"E_MUTABILITY","function main():\n    val x = 1\n    x = 2\n"},
        {"E_CONTROL","function main():\n    break\n"},
        {"E_RETURN","function main() -> Int:\n    pass\n"}
    };
    for (auto& [code,text] : cases) rejects(code,[&]{compile(text);});
    auto long_expr=std::string("function main() -> Int:\n    return 1");
    for (unsigned i=0;i<1000;++i) long_expr+=" + 1";
    rejects("E_LIMIT",[&]{compile(long_expr);});
    frontend::Limits bounded; bounded.nesting=16;
    rejects("E_LIMIT",[&]{compile("function main() -> Int:\n    return "+
        std::string(20,'(')+"42"+std::string(20,')')+"\n",bounded);});
    frontend::Limits small; small.tokens=10;
    rejects("E_LIMIT",[&]{compile("function main() -> Int:\n    return 1 + 2 + 3\n",small);});
    try {
        compile("function main():\n    val x = 1\n    val x = 2\n");
    } catch (const Diagnostic& d) {
        check(d.code=="E_NAME" && d.span.begin==39 && d.related.size()==1 && d.related[0].span.begin==25,
              "duplicate declaration source origins");
        return;
    }
    throw std::runtime_error("missing duplicate source diagnostic");
}
void native_source() {
    auto m=compile("function main(a: Int[32], b: Int[32]) -> Int[32]:\n    return a + b\n");
    check(interpret(m,"main",{numeric::convert_exact(integer("20"),Type::integer(32)),
                              numeric::convert_exact(integer("22"),Type::integer(32))}).str()=="42","native source interpreter value");
    auto artifact=emit_object(m,"main");
    check(!artifact.object.empty() && artifact.entry.parameters.size()==2 && artifact.entry.result==Type::integer(32),
          "source emits real object");
    auto big=compile("function main(a: Int) -> Int:\n    return a + 1\n");
    check(emit_object(big,"main").entry.bigint_runtime,"source Int emits modular runtime object");
}
void tuple_source() {
    auto source=R"LANG(function divide(a: Int, b: Int) -> (Int, Int):
    return (a // b, a % b)

function main(a: Int, b: Int) -> (Int, (Bool, Int), (Int,)):
    val (q, r) = divide(a, b)
    var (x, (_, y)) = (q, (false, r))
    x += 1
    do:
        val (x, _) = (999, 888)
        val _ = x
    return (x, (q * b + r == a, y), (divide(a, b)[1 - 1],))
)LANG";
    check(run(source,{integer("17"),integer("5")}).str()=="(4, (true, 2), (3,))","nested tuple declaration, projection and shadowing");
    check(run("function main() -> (Int,):\n    return (42,)\n").str()=="(42,)","singleton tuple");
    check(run("function main() -> Int:\n    return (42)\n").str()=="42","grouping is not a tuple");
    check(run("function main() -> Unit:\n    return ()\n")==Value::unit(),"unit is not a tuple");
    check(run("function main() -> Bool:\n    return (1, (true, 2)) == (1, (true, 2))\n")==Value::boolean(true),"structural tuple equality");
    check(run("function main() -> Bool:\n    return (1, (true, 2)) != (1, (true, 3))\n")==Value::boolean(true),"structural tuple inequality");
    const std::pair<std::string_view,std::string_view> failures[]={
        {"E_INDEX","function main(i: Int) -> Int:\n    return (1, 2)[i]\n"},
        {"E_INDEX","function main() -> Int:\n    return (1, 2)[-1]\n"},
        {"E_INDEX","function main() -> Int:\n    return (1, 2)[2]\n"},
        {"E_INDEX","function main() -> Int:\n    return (1, 2)[true]\n"},
        {"E_TYPE","function main() -> Bool:\n    return (1, true) == (true, 1)\n"},
        {"E_TYPE","function main():\n    val (x, y) = (1,)\n"},
        {"E_NAME","function main():\n    val (x, (y, x)) = (1, (2, 3))\n"},
        {"E_MUTABILITY","function main():\n    val (x, y) = (1, 2)\n    x = 3\n"},
        {"E_NAME","function main():\n    val (x, y) = (1, x)\n"},
        {"E_NAME","function main():\n    do:\n        val (x, y) = (1, 2)\n    ignore x\n"},
        {"E_SYNTAX","function main():\n    val (x) = (1,)\n"},
    };
    for (auto [code,text]:failures) rejects(code,[&]{compile(text);});
}
void named_product_source() {
    constexpr auto program=R"LANG(function main(a: Int) -> record(before: Box, after: Box, ok: Bool):
    val old = Box(data = Point(y = 2, x = a), active = true)
    var changed = old
    changed.data.x += 5
    changed.data.y = changed.data.x * 2
    return record(ok = old.data.x == a, after = changed, before = old)

struct Box:
    var data: Point
    active: Bool

struct Point:
    var x: Int
    var y: Int
)LANG";
    auto got=run(program,{integer("10")});
    check(got.str()=="record(after = Box(data = Point(x = 15, y = 30), active = true), before = Box(data = Point(x = 10, y = 2), active = true), ok = true)","forward named types, structural record, nested value update");
    check(run(R"LANG(function accept(p: record(z: Int, a: Bool)) -> Bool:
    return p.a
function main() -> Bool:
    return accept(record(a = true, z = 1)) and record(z = 1, a = true) == record(a = true, z = 1)
)LANG")==Value::boolean(true),"record order-independent structural type and equality");
    check(run(R"LANG(function difference(a: Int, b: Int) -> Int:
    return a - b
function main() -> Int:
    return difference(b = 3, a = 10)
)LANG").str()=="7","named function arguments");
    check(run("struct Empty:\n    pass\nfunction main() -> Empty:\n    return Empty()\n").str()=="Empty()","empty nominal product");
    check(run("struct lower:\n    x: Int\nfunction main() -> Int:\n    return lower(x = 5).x\n").str()=="5","casing does not determine constructor identity");
    const std::pair<std::string_view,std::string_view> failures[]={
        {"E_NAME","struct X:\n    a: Int\n    a: Bool\nfunction main():\n    pass\n"},
        {"E_NAME","struct X:\n    pass\nstruct X:\n    pass\nfunction main():\n    pass\n"},
        {"E_NAME","struct X:\n    pass\nfunction X():\n    pass\n"},
        {"E_NAME","struct Int:\n    pass\nfunction main():\n    pass\n"},
        {"E_NAME","function main(a: Unknown):\n    pass\n"},
        {"E_TYPE","struct X:\n    self: X\nfunction main():\n    pass\n"},
        {"E_TYPE","struct X:\n    a: Y\nstruct Y:\n    b: (X, Int)\nfunction main():\n    pass\n"},
        {"E_FIELD","struct X:\n    a: Int\nfunction main(x: X) -> Int:\n    return x.b\n"},
        {"E_TYPE","struct X:\n    a: Int\nstruct Y:\n    a: Int\nfunction main() -> X:\n    return Y(a = 1)\n"},
        {"E_TYPE","struct X:\n    a: Int\nfunction main() -> X:\n    return record(a = 1)\n"},
        {"E_MUTABILITY","struct X:\n    var a: Int\nfunction main():\n    val x = X(1)\n    x.a = 2\n"},
        {"E_MUTABILITY","struct X:\n    a: Int\nfunction main():\n    var x = X(1)\n    x.a = 2\n"},
        {"E_MUTABILITY","struct Inner:\n    var a: Int\nstruct Outer:\n    inner: Inner\nfunction main():\n    var x = Outer(Inner(1))\n    x.inner.a = 2\n"},
        {"E_MUTABILITY","function main():\n    var x = record(a = 1)\n    x.a = 2\n"},
        {"E_TYPE","struct X:\n    var a: Int\nfunction main():\n    var x = X(1)\n    x.a = false\n"},
        {"E_ARGUMENT","struct X:\n    a: Int\n    b: Int\nfunction main() -> X:\n    return X(a = 1, 2)\n"},
        {"E_ARGUMENT","struct X:\n    a: Int\n    b: Int\nfunction main() -> X:\n    return X(1, a = 2)\n"},
        {"E_ARGUMENT","struct X:\n    a: Int\nfunction main() -> X:\n    return X(b = 1)\n"},
        {"E_ARGUMENT","struct X:\n    a: Int\nfunction main() -> X:\n    return X()\n"},
        {"E_NAME","function main():\n    val x = record(a = 1, a = 2)\n"},
        {"E_NAME","function main(x: record(a: Int, a: Bool)):\n    pass\n"},
        {"E_SYNTAX","function main():\n    val x = record()\n"},
        {"E_TYPE","struct X:\n    a: Int = false\nfunction main():\n    pass\n"},
    };
    for (auto [code,text]:failures) rejects(code,[&]{compile(text);});
    auto expanded=std::string("struct T0:\n    field: Int\n");
    for (unsigned i=1;i<=13;++i) {
        auto n=std::to_string(i),p=std::to_string(i-1);
        expanded+="struct T"+n+":\n    left: T"+p+"\n    right: T"+p+"\n";
    }
    expanded+="function main():\n    pass\n";
    rejects("E_LIMIT",[&]{compile(expanded);});
}
void enum_source() {
    constexpr auto read=R"LANG(enum Reading:
    Missing
    Measured(value: Int, valid: Bool)
function main(n: Int) -> Int:
    val reading = Measured(valid = true, value = n)
    val (a, b) = match reading:
        case Measured(value = val value, valid = true):
            (value, 1)
        case Reading.Measured(value = val value, valid = false):
            (value, -1)
        case Missing:
            (0, 0)
    var result = 0
    result = match reading:
        case Measured(val v, _) if v > 0:
            a + b
        case Measured(*_):
            a - b
        case Missing:
            0
    return result
)LANG";
    check(run(read,{integer("10")}).str()=="11","enum value match binding, named payload, finite Bool coverage and assignment");
    check(run(read,{integer("-10")}).str()=="-11","guard failure goes to next case");
    check(run(R"LANG(function main() -> Int:
    return match (1, 2):
        case (val item, 2) | (1, val item) if item == 2:
            item
        case _:
            0
)LANG").str()=="0","first successful alternative binds once, guard not retried");
    check(run(R"LANG(function main() -> Int:
    return match (1, 3):
        case (val item, 2) | (1, val item) if item > 0:
            item
        case _:
            0
)LANG").str()=="3","second alternative capture reaches common guard");
    check(run(R"LANG(enum Outer:
    Entry(data: Inner)
    Empty
enum Inner:
    Yes(value: Int)
    No
function main() -> Int:
    return match Outer.Entry(Inner.Yes(7)):
        case Entry(Yes(val x)):
            x
        case Entry(No):
            0
        case Empty:
            -1
)LANG").str()=="7","nested enum pattern exhaustiveness");
    check(run(R"LANG(function main() -> Int:
    val p = record(z = 1, a = true)
    return match p:
        case record(a = true, *_):
            p.z
        case record(a = false, z = val z):
            z + 1
)LANG").str()=="1","open and closed record patterns");
    check(run(R"LANG(struct Box:
    flag: Bool
    x: Int
function main() -> Int:
    return match Box(true, 8):
        case Box(flag = true, x = val x):
            x
        case Box(false, *_):
            -1
)LANG").str()=="8","named and positional struct patterns");
    check(run(R"LANG(function main() -> Int:
    return match (1 as UInt[1]):
        case 0:
            10
        case 1:
            20
)LANG").str()=="20","finite fixed integer coverage");
    check(run(R"LANG(function main(n: Int) -> Int:
    var result = 5
    match n:
        case 1:
            result = 10
    return result
)LANG",{integer("2")}).str()=="5","partial statement match falls through");
    check(run(R"LANG(function main() -> Int:
    match true:
        case true:
            return 1
        case false:
            return 2
)LANG").str()=="1","exhaustive statement return flow");
    check(run(R"LANG(enum A:
    None
enum B:
    None
function main() -> Bool:
    return match A.None:
        case None:
            true
)LANG")==Value::boolean(true),"qualified values and context-resolved variant patterns");
    const std::pair<std::string_view,std::string_view> failures[]={
        {"E_NAME","enum A:\n    X\n    X\nfunction main():\n    pass\n"},
        {"E_NAME","enum A:\n    X(a: Int, a: Bool)\nfunction main():\n    pass\n"},
        {"E_TYPE","enum A:\n    X(a: A)\nfunction main():\n    pass\n"},
        {"E_ARGUMENT","enum A:\n    X\nfunction main() -> A:\n    return A.X()\n"},
        {"E_ARGUMENT","enum A:\n    X(a: Int)\nfunction main() -> A:\n    return A.X\n"},
        {"E_NAME","enum A:\n    X\nenum B:\n    X\nfunction main():\n    val x = X\n"},
        {"E_TYPE","enum A:\n    X\nenum B:\n    X\nfunction main() -> A:\n    return B.X\n"},
        {"E_MATCH","enum A:\n    X\n    Y\nfunction main(a: A) -> Int:\n    return match a:\n        case X:\n            1\n"},
        {"E_MATCH","function main(x: Bool) -> Int:\n    return match x:\n        case _ if x:\n            1\n"},
        {"E_PATTERN","function main(x: Bool) -> Int:\n    return match x:\n        case _:\n            1\n        case true:\n            2\n"},
        {"E_PATTERN","function main(x: Bool) -> Int:\n    return match x:\n        case _ | true:\n            1\n"},
        {"E_PATTERN","function main(x: (Int, Int)) -> Int:\n    return match x:\n        case (val a, _) | (_, val b):\n            1\n        case _:\n            0\n"},
        {"E_PATTERN","function main(x: (Int, Bool)) -> Int:\n    return match x:\n        case (val a, _) | (_, val a):\n            1\n        case _:\n            0\n"},
        {"E_NAME","function main(x: (Int, Int)) -> Int:\n    return match x:\n        case (val a, val a):\n            a\n"},
        {"E_PATTERN","enum A:\n    X(a: Int, b: Int)\nfunction main(x: A) -> Int:\n    return match x:\n        case X(val a):\n            a\n"},
        {"E_PATTERN","enum A:\n    X(a: Int, b: Int)\nfunction main(x: A) -> Int:\n    return match x:\n        case X(_, a = val v):\n            v\n"},
        {"E_FIELD","enum A:\n    X(a: Int)\nfunction main(x: A) -> Int:\n    return match x:\n        case X(b = val v):\n            v\n"},
        {"E_NAME","enum A:\n    X(a: Int)\n    Y\nfunction main(x: A) -> Int:\n    match x:\n        case X(val value):\n            ignore value\n        case Y:\n            ignore value\n    return 0\n"},
        {"E_TYPE","function main(x: Bool) -> Int:\n    return match x:\n        case true:\n            1\n        case false:\n            false\n"},
        {"E_MATCH","function main(x: Bool) -> Int:\n    return match x:\n        case _:\n            pass\n"},
    };
    for (auto [code,text]:failures) rejects(code,[&]{compile(text);});
}
void result_source() {
    constexpr std::string_view definitions=R"LANG(struct Box[T]:
    value: T
struct Marker[T]:
    pass
enum Problem:
    Zero
function divide(a: Int, b: Int) -> Result[Int, Problem]:
    if b == 0:
        return Err(Problem.Zero)
    return Ok(a // b)
)LANG";
    auto program=std::string(definitions);
    auto compile_more=[&](std::string_view tail){return compile(program+std::string(tail));};
    auto eval=[&](std::string_view tail,std::vector<Value> a={}){return interpret(compile_more(tail),"main",a);};
    check(eval(R"LANG(function main() -> Bool:
    val r = divide(2, 1)
    assert r == Ok(2)
    assert Err(Problem.Zero) != r
    return divide(1, 0) == divide(2, 0)
)LANG")==Value::boolean(true),"plain Result equality handles both outcomes and permits reuse");
    check(eval(R"LANG(function main(a: Int, b: Int) -> Result[Box[Int], Problem]:
    val q = divide(a, b)?
    return Ok(Box(q))
)LANG",{integer("17"),integer("5")}).str()=="Result[Box[Int], Problem].Ok(value = Box[Int](value = 3))","generic result success");
    check(eval(R"LANG(function main(a: Int, b: Int) -> Result[Box[Int], Problem]:
    val q = divide(a, b)?
    return Ok(Box(q // 0))
)LANG",{integer("17"),integer("0")}).str()=="Result[Box[Int], Problem].Err(error = Problem.Zero)","propagation skips later computation");
    check(eval("function main() -> Option[Option[Int]]:\n    return Some(None)\n").str()=="Option[Option[Int]].Some(value = Option[Int].None)","context inferred nested Option");
    check(eval("function main():\n    val x = Marker::[Int]()\n    val y = Marker::[Bool]()\n    ignore (x, y)\n")==Value::unit(),"phantom specializations coexist");
    check(eval("function main() -> Option[Int]:\n    return Option::[Int].None\n").str()=="Option[Int].None","explicit nullary specialization");
    check(eval(R"LANG(function main() -> Int:
    val r = divide(17, 5)
    return match r:
        case Ok(val n):
            n
        case Err(_):
            0
)LANG").str()=="3","exhaustive result handling");
    check(eval(R"LANG(function main():
    val pair = (divide(1, 0), divide(1, 1))
    ignore pair[0]
    ignore pair[1]
    var r = divide(1, 1)
    ignore r
    r = divide(2, 1)
    ignore r
)LANG")==Value::unit(),"field-sensitive result handling and replacement");
    check(eval(R"LANG(function main():
    var i = 2
    while i > 0:
        val r = divide(i, 1)
        ignore r
        i -= 1
        if i == 1:
            continue
        break
)LANG")==Value::unit(),"loop-local obligations handled on all exits");
    check(eval(R"LANG(function use(r: Result[Int, Problem]):
    ignore r
function main():
    val r = divide(1, 1)
    use(r)
)LANG")==Value::unit(),"result transfer to checked parameter");
    const std::vector<std::pair<std::string_view,std::string_view>> failures={
        {"E_TYPE","function main(x: Box):\n    ignore x\n"},
        {"E_TYPE","function main() -> Box[Bool]:\n    return Box(1)\n"},
        {"E_INFER","function main():\n    val x = None\n    ignore x\n"},
        {"E_INFER","function main():\n    val x = Ok(1)\n    ignore x\n"},
        {"E_PROPAGATE","function main() -> Bool:\n    return true?\n"},
        {"E_PROPAGATE","function main() -> Int:\n    return divide(1, 1)?\n"},
        {"E_MUST_USE","function main():\n    divide(1, 1)\n"},
        {"E_MUST_USE","function main():\n    val r = divide(1, 1)\n"},
        {"E_MUST_USE","function main():\n    var r = divide(1, 1)\n    r = divide(2, 1)\n    ignore r\n"},
        {"E_MUST_USE","function main(x: Bool):\n    val r = divide(1, 1)\n    if x:\n        ignore r\n"},
        {"E_MUST_USE","function main() -> Result[Int, Problem]:\n    val r = divide(1, 1)\n    val n = divide(2, 1)?\n    ignore r\n    return Ok(n)\n"},
        {"E_MUST_USE","function main(r: Result[Int, Problem]):\n    pass\n"},
        {"E_MUST_USE","function main():\n    val pair = (divide(1, 1), divide(2, 1))\n    ignore pair[0]\n"},
        {"E_MUST_USE","function main() -> Result[Bool, Problem]:\n    return Ok(divide(1, 1) == Ok(divide(1, 0)?))\n"},
        {"E_MUST_USE","function main() -> Bool:\n    val a: Result[Result[Int, Problem], Problem] = Ok(divide(1, 1))\n    return a == a\n"},
        {"E_MUST_USE","function main(b: Bool) -> Bool:\n    val a = divide(1, 1)\n    return b and a == Ok(1)\n"},
        {"E_MUST_USE","function main():\n    match divide(1, 1):\n        case Ok(_):\n            pass\n"},
        {"E_MUST_USE","function main(x: Bool):\n    while x:\n        val r = divide(1, 1)\n        break\n"},
        {"E_MUST_USE","function main() -> Result[(Result[Int, Problem], Int), Problem]:\n    return Ok((divide(1, 1), divide(2, 1)?))\n"},
    };
    for (const auto& [code,tail]:failures) rejects(code,[&]{compile_more(tail);});
}

void generic_functions() {
    constexpr std::string_view source=R"LANG(struct Box[T]:
    value: T
enum Problem:
    Invalid
function identity[T](value: T) -> T:
    return value
function swap[A, B](a: A, b: B) -> (B, A):
    return (b, a)
function optional[T]() -> Option[T]:
    return None
function boxed[T](x: T) -> Box[T]:
    val b: Box[T] = Box::[T](x)
    return b
function same[T](first: T, second: T) -> Bool:
    return first == second
function recurse[T](x: T, n: Int) -> T:
    if n == 0:
        return identity(x)
    return recurse(x, n - 1)
function verify[T, E](value: Result[T, E]) -> Result[T, E]:
    val v = value?
    return Ok(identity(v))
function unused[T](v: T) -> T:
    return v
function main(n: Int) -> (Int, Bool, (Bool, Int), Option[Int], Box[Int], Bool):
    val a = identity(n)
    val b = identity::[Bool](true)
    val c = swap(b = b, a = a)
    val z: Option[Int] = optional()
    val d = boxed(recurse(n, 3))
    return (a, b, c, z, d, same(None, Some(a)))
function error_path() -> Result[Int, Problem]:
    return verify(Err(Problem.Invalid))
function success_path() -> Result[Int, Problem]:
    return verify(Ok(42))
)LANG";
    auto m=compile(source);
    const auto value=integer("123456789012345678901234567890");
    check(interpret(m,"main",{value}).str()=="(123456789012345678901234567890, true, (true, 123456789012345678901234567890), Option[Int].None, Box[Int](value = 123456789012345678901234567890), false)","generic function context/inference, recursion and deferred arguments");
    check(interpret(m,"success_path").str()=="Result[Int, Problem].Ok(value = 42)","generic result succeeds");
    check(interpret(m,"error_path").str()=="Result[Int, Problem].Err(error = Problem.Invalid)","generic propagation preserves error");
    std::set<std::string> names;
    for (const auto& f:m.get().functions) names.insert(f.name);
    check(names.size()==m.get().functions.size() && names.contains("identity::[Int]") &&
          names.contains("identity::[Bool]") && names.contains("same::[Option[Int]]") &&
          !names.contains("unused") && !names.contains("identity"),"only concrete distinct demanded instances reach MIR");
    check(run(R"LANG(function pass_through[T](value: T, n: Int) -> T:
    if n == 0:
        return value
    return bounce(value, n - 1)
function bounce[T](value: T, n: Int) -> T:
    return pass_through(value, n)
function main() -> Bool:
    return pass_through(true, 4)
)LANG")==Value::boolean(true),"mutual generic recursion terminates with stable specialization");
    check(run(R"LANG(function phantom[T]() -> Int:
    return 7
function main() -> Int:
    return phantom::[Int]() + phantom::[Bool]()
)LANG").str()=="14","explicit phantom specialization");
    check(run(R"LANG(function unify[T](a: T, b: T) -> T:
    ignore b
    return a
function helper[T](value: T) -> T:
    return value
function main() -> (Int, Option[Int]):
    val pair = unify((helper(1), None), (helper(2), Some(3)))
    return pair
)LANG").str()=="(1, Option[Int].None)","nested failed inference rolls back before retry");
    check(run(R"LANG(function cast_to[T](value: Int[8]) -> T:
    return value as T
function main() -> Int:
    return cast_to(42 as Int[8])
)LANG").str()=="42","substitution in conversion target");
    const std::vector<std::pair<std::string_view,std::string_view>> failures={
        {"E_NAME","function f[T, T](value: T) -> T:\n    return value\n"},
        {"E_NAME","function f[T](value: Unknown) -> T:\n    return value\n"},
        {"E_NAME","function f[T](x: T, x: T) -> T:\n    return x\n"},
        {"E_NAME","function f[T](T: T) -> T:\n    return T\n"},
        {"E_INFER","function f[T]() -> Int:\n    return 1\nfunction main():\n    ignore f()\n"},
        {"E_INFER","function f[T](x: T) -> T:\n    return x\nfunction main():\n    ignore f::[Int, Bool](1)\n"},
        {"E_TYPE","function f[T](x: T, y: T) -> T:\n    return x\nfunction main():\n    ignore f(1, true)\n"},
        {"E_TYPE","function f[T](x: T) -> T:\n    return x\nfunction main() -> Bool:\n    return f(1)\n"},
        {"E_TYPE","function f[T](x: T) -> T:\n    return x + x\nfunction main() -> Bool:\n    return f(true)\n"},
        {"E_MUST_USE","function f[T](x: T):\n    pass\nfunction main(x: Result[Int, Bool]):\n    f(x)\n"},
        {"E_INFER","function f[T](x: T) -> T:\n    return x\nfunction main():\n    ignore f(None)\n"},
    };
    for (auto [code,text]:failures) rejects(code,[&]{compile(text);});
    try {
        compile("function f[T](x: T) -> T:\n    return x + x\nfunction main() -> Bool:\n    return f(true)\n");
        throw std::runtime_error("missing specialization diagnostic");
    } catch (const Diagnostic& d) {
        check(d.code=="E_TYPE" && !d.related.empty() && d.related.back().label=="instantiation of f::[Bool]","error includes specific instantiation call site");
    }
    auto ast=frontend::parse(source,"generic-budget.lsyn");
    hir::Limits small; small.specializations=1;
    rejects("E_LIMIT",[&]{hir::compile(ast,small);});
    auto growing=frontend::parse("function grow[T](x: T):\n    grow((x, x))\nfunction main():\n    grow(1)\n","growing.lsyn");
    auto ready=hir::prepare(growing);
    const auto main=std::find_if(ready.functions.begin(),ready.functions.end(),[](const auto& f){return f.name=="main";});
    check(main!=ready.functions.end(),"specialization root");
    auto root=hir::resolve_instance(ready,main-ready.functions.begin());
    ready.request(root.specializations,small);
    check(ready.instantiated.size()==1,"only the initial specialization is registered");
    auto recursive=hir::resolve_instance(ready,ready.functions.size()-1);
    auto before=ready.specialization_nodes;
    small.specializations=4;
    rejects("E_LIMIT",[&]{ready.request(recursive.specializations,small);});
    check(ready.instantiated.size()==1 && ready.specialization_nodes==before,
          "growth proof rejects before expanding a second instance");
    small.specializations=4;
    rejects("E_LIMIT",[&]{hir::compile(growing,small);});
    small.specializations=4096; small.specialization_nodes=3;
    rejects("E_LIMIT",[&]{hir::compile(ast,small);});
    // Both calls use one immutable type list but request different templates.
    // The second must still consume its share of the per-body node budget.
    auto shared=frontend::parse(R"LANG(type Pair = (Int, Bool)
function one[T]() -> Int:
    return 1
function two[T]() -> Int:
    return 2
function main() -> Int:
    return one::[Pair]() + two::[Pair]()
)LANG","shared-budget.lsyn");
    small.specialization_nodes=5;
    try {
        hir::compile(shared,small);
        throw std::runtime_error("missing shared argument budget diagnostic");
    } catch (const Diagnostic& d) {
        check(d.code=="E_LIMIT" && std::string_view(d.what()).find("request arguments")!=std::string_view::npos,
              "reused measurements still charge each generic request");
    }
    check(interpret(hir::compile(shared),"main").str()=="3","shared arguments retain distinct callees");
}

void interface_methods() {
    constexpr std::string_view shapes=R"LANG(struct Point:
    x: Int
    y: Int
struct Segment:
    length: Int
interface Measured:
    function magnitude(self: Self) -> Int
interface Shiftable extends Measured:
    function shift(self: Self, by: Int) -> Self
interface Tagged:
    function tag(self: Self) -> Bool
impl Shiftable for Point:
    function magnitude(self: Self) -> Int:
        return self.x * self.x + self.y * self.y
    function shift(self: Point, by: Int) -> Self:
        return Point(self.x + by, self.y + by)
extend Point:
    public function origin() -> Self:
        return Point(0, 0)
    function tag(self: Self) -> Bool:
        return true
    function attach[T](self: Self, value: T) -> (Point, T):
        return (self, value)
extend Segment:
    function magnitude(self: Self) -> Int:
        return self.length
    function tag(self: Self) -> Bool:
        return false
function summarize[T: Measured & Tagged](item: T) -> (Int, Bool):
    return (item.magnitude(), item.tag())
function main(n: Int) -> ((Int, Bool), (Int, Bool), (Point, Bool)):
    val point = Point.origin().shift(by = n)
    return (summarize(point), summarize(Segment(n)), point.shift(0).attach::[Bool](true))
)LANG";
    auto module=compile(shapes);
    hir::Limits tiny; tiny.interface_nodes=3;
    auto parsed=frontend::parse(shapes,"interface-budget.lsyn");
    rejects("E_LIMIT",[&]{hir::compile(parsed,tiny);});
    tiny.interface_nodes=1000000; tiny.interface_checks=1;
    rejects("E_LIMIT",[&]{hir::compile(parsed,tiny);});
    auto infer=hir::prepare(frontend::parse(R"LANG(interface Read[T]:
    function read(self: Self) -> T
struct Sample:
    n: Int
impl Read[Int] for Sample:
    function read(self: Self) -> Int:
        return self.n
function get[X: Read[T], T](item: X) -> T:
    return item.read()
function probe():
    ignore get(Sample(1))
)LANG","interface-inference-budget.lsyn"));
    auto inference_probe=std::find_if(infer.functions.begin(),infer.functions.end(),[](const auto& f){return f.name=="probe";});
    check(inference_probe!=infer.functions.end(),"inference quota probe");
    const auto inference_index=inference_probe-infer.functions.begin();
    check(hir::resolve_instance(infer,inference_index).specializations.size()==1,"interface inference with default limits");
    try {
        hir::resolve_instance(infer,inference_index,tiny);
        throw std::runtime_error("missing explicit inference quota diagnostic");
    } catch (const Diagnostic& d) {
        check(d.code=="E_LIMIT" && std::string_view(d.what()).find("interface inference")!=std::string_view::npos,
              "an explicit interface work quota also covers inference");
    }
    auto counted=tiny;
    counted.interface_checks=3;
    check(hir::resolve_instance(infer,inference_index,counted).specializations.size()==1,
          "one inferred call fits the explicit three-step proof quota");
    inference_probe->body.push_back(inference_probe->body.front());
    rejects("E_LIMIT",[&]{hir::resolve_instance(infer,inference_index,counted);});
    check(hir::resolve_instance(infer,inference_index).specializations.size()==1,
          "repeated calls reuse proofs with default limits");
    // Isolate live proof storage from declaration storage by preparing first.
    auto bounded=hir::prepare(frontend::parse(R"LANG(interface Readable:
    function read(self: Self) -> Int
struct Box[T]:
    value: Int
extend[T: Readable] Box[T]:
    function read(self: Self) -> Int:
        return self.value
extend Int:
    function read(self: Self) -> Int:
        return self
function use[T: Readable](v: T) -> Int:
    return v.read()
function probe(v: Box[Int]) -> Int:
    return use(v)
)LANG","proof-storage.lsyn"));
    auto probe=std::find_if(bounded.functions.begin(),bounded.functions.end(),[](const auto& f){return f.name=="probe";});
    check(probe!=bounded.functions.end(),"prepared structural proof");
    auto index=static_cast<std::size_t>(probe-bounded.functions.begin());
    hir::resolve_instance(bounded,index);
    hir::Limits storage;
    storage.interface_nodes=1;
    rejects("E_LIMIT",[&]{hir::resolve_instance(bounded,index,storage);});
    storage.interface_nodes=1000000;
    storage.interface_checks=1;
    rejects("E_LIMIT",[&]{hir::resolve_instance(bounded,index,storage);});
    check(interpret(module,"main",{integer("5")}).str()=="((50, true), (5, false), (Point(x = 5, y = 5), true))",
          "explicit and structural conformance, inherited contract, computed receiver, generic method");
    check(run(R"LANG(struct Box[T]:
    value: T
extend Box[Int]:
    function read(self: Self) -> Int:
        return self.value
extend Int:
    function doubled(self: Self) -> Int:
        return self * 2
function main() -> Int:
    return Box(21).read().doubled()
)LANG").str()=="42","concrete generic owner and primitive receiver method");
    check(run(R"LANG(struct Point:
    value: Int
interface Factory:
    function create(value: Int) -> Self
    function read(self: Self) -> Int
extend Point:
    function create(value: Int) -> Self:
        return Point(value)
impl Factory for Point:
    function read(self: Self) -> Int:
        return self.value
function checked[T: Factory](x: T) -> T:
    return x
function main() -> Point:
    return checked(Point.create(7))
)LANG").str()=="Point(value = 7)","associated interface function and explicit reuse of extension");
    check(run(R"LANG(struct Sample:
    value: Int
interface Base:
    function read(self: Self) -> Int
interface Left extends Base:
    function positive(self: Self) -> Bool
interface Right extends Base:
    function negative(self: Self) -> Bool
interface Combined extends (Left, Right,):
    function zero(self: Self) -> Bool
impl Combined for Sample:
    function read(self: Self) -> Int:
        return self.value
    function positive(self: Self) -> Bool:
        return self.value > 0
    function negative(self: Self) -> Bool:
        return self.value < 0
    function zero(self: Self) -> Bool:
        return self.value == 0
function read[T: Base](x: T) -> Int:
    return x.read()
function main() -> Int:
    return read(Sample(42))
)LANG").str()=="42","diamond inheritance deduplicates identical contract");
    const std::vector<std::pair<std::string_view,std::string_view>> failures={
        {"E_INTERFACE","interface I extends Missing:\n    function read(self: Self) -> Int\n"},
        {"E_INTERFACE","interface A extends B:\n    function read(self: Self) -> Int\ninterface B extends A:\n    function read(self: Self) -> Int\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Self) -> Int\ninterface B extends A, A:\n    function test(self: Self)\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Self) -> Int\ninterface B:\n    function read(self: Self) -> Bool\ninterface C extends A, B:\n    function test(self: Self)\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Int) -> Int\n"},
        {"E_INTERFACE","interface A:\n    function read(x: Int, self: Self) -> Int\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Self) -> Int\n    function read(self: Self) -> Int\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Self) -> Int\n    function other(self: Self) -> Int\nimpl A for Int:\n    function read(self: Self) -> Int:\n        return self\n"},
        {"E_SYNTAX","interface A:\n    pass\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Self) -> Int\nimpl A for Int:\n    function read(self: Self) -> Bool:\n        return true\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Self) -> Int\nimpl A for Int:\n    function other(self: Self) -> Int:\n        return self\n"},
        {"E_INTERFACE","extend Int:\n    function wrong(self: Bool):\n        pass\n"},
        {"E_INTERFACE","extend Int:\n    function wrong(x: Int, self: Int):\n        pass\n"},
        {"E_INTERFACE","extend Int:\n    function id(self: Int) -> Int:\n        return self\nextend Int:\n    function id(self: Int) -> Int:\n        return self\n"},
        {"E_NAME","extend Int:\n    function id[Self](self: Int, a: Self) -> Self:\n        return a\n"},
        {"E_NAME","extend Int:\n    function create() -> Int:\n        return 1\nfunction main(x: Int) -> Int:\n    return x.create()\n"},
        {"E_NAME","extend Int:\n    function id(self: Int) -> Int:\n        return self\nfunction main() -> Int:\n    return Int.id(1)\n"},
        {"E_INTERFACE","function read[T: Missing](x: T) -> T:\n    return x\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Self) -> Int\nfunction read[T: A & A](x: T) -> T:\n    return x\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Self) -> Int\nfunction read[T: A](x: T) -> T:\n    return x\nfunction main() -> Int:\n    return read(1)\n"},
        {"E_INTERFACE","interface A:\n    function read(self: Self, amount: Int) -> Int\nextend Int:\n    function read(self: Self, other: Int) -> Int:\n        return other\nfunction read[T: A](x: T) -> T:\n    return x\nfunction main() -> Int:\n    return read(1)\n"},
        {"E_ARGUMENT","extend Int:\n    function add(self: Self, x: Int) -> Int:\n        return self + x\nfunction main() -> Int:\n    val x = 1\n    return x.add(self = 2, x = 3)\n"},
    };
    for (auto [code,text]:failures) rejects(code,[&]{compile(text);});
}

void parameterized_interfaces() {
    constexpr std::string_view source=R"LANG(struct Box[T]:
    value: T
struct Pair[A, B]:
    first: A
    second: B
interface Reader[T]:
    function read(self: Self) -> T
interface Factory[T] extends Reader[T]:
    function create(value: T) -> Self
impl[T] Factory[T] for Box[T]:
    function create(value: T) -> Self:
        return Box(value)
    function read(self: Self) -> T:
        return self.value
extend[T] Box[T]:
    function attach[U](self: Self, item: U) -> (T, U):
        return (self.value, item)
    function pair[U](first: T, second: U) -> (Box[T], U):
        return (Box(first), second)
interface Deep:
    function deep_read(self: Self) -> Int
extend[T: Reader[Int]] Box[T]:
    function deep_read(self: Self) -> Int:
        return self.value.read()
extend[T] Pair[T, Int]:
    function marker(self: Self) -> Int:
        return 1
extend[T] Pair[T, Bool]:
    function marker(self: Self) -> Int:
        return 2
function read[X: Reader[T], T](item: X) -> T:
    return item.read()
function deep[X: Deep](item: X) -> Int:
    return item.deep_read()
function main(n: Int) -> (Int, Bool, (Int, Bool), (Box[Int], Bool), Int, Int, Int):
    val x = read(Box::[Int].create(n))
    val y = read(Box(true))
    val p = Box(n).attach::[Bool](true)
    val q = Box::[Int].pair::[Bool](n, false)
    return (x, y, p, q, deep(Box(Box(n))), Pair(0, 0).marker(), Pair(0, true).marker())
)LANG";
    auto m=compile(source);
    check(interpret(m,"main",{integer("42")}).str()=="(42, true, (42, true), (Box[Int](value = 42), false), 42, 1, 2)",
          "generic inherited interfaces, owner/method arguments, inferred result, recursive owner proof, disjoint families");
    check(run(R"LANG(struct Box[T]:
    value: T
interface Reader[T]:
    function read(self: Self) -> T
interface Nested[T] extends Reader[Box[T]]:
    function plain(self: Self) -> T
struct IntReader:
    value: Int
impl Nested[Int] for IntReader:
    function read(self: Self) -> Box[Int]:
        return Box(self.value)
    function plain(self: Self) -> Int:
        return self.value
function pull[X: Reader[Box[T]], T](item: X) -> T:
    return item.read().value
function main() -> Int:
    val n = pull(IntReader(7))
    return n
)LANG").str()=="7","parameterized ancestor and nested constraint infer result");
    check(run(R"LANG(struct Box[T]:
    value: T
interface Read[T]:
    function read(self: Self) -> T
extend[T] Box[T]:
    function read(self: Self) -> T:
        return self.value
function map[X: Read[T], T](x: X, fallback: Option[T]) -> T:
    ignore fallback
    return x.read()
function main() -> Int:
    val r = map(fallback = None, x = Box(7))
    return r
)LANG").str()=="7","interface inference enables deferred contextual argument");
    const std::vector<std::pair<std::string_view,std::string_view>> failures={
        {"E_INTERFACE","interface I[T]:\n    function read(self: Self) -> T\nfunction f[X: I](x: X):\n    pass\n"},
        {"E_INTERFACE","interface I[T]:\n    function read(self: Self) -> T\nfunction f[X: I[Int, Bool]](x: X):\n    pass\n"},
        {"E_NAME","interface I[T]:\n    function read(self: Self) -> T\nfunction f[X: I[Missing]](x: X):\n    pass\n"},
        {"E_NAME","interface I[Self]:\n    function read(self: Self) -> Int\n"},
        {"E_INTERFACE","interface I[T]:\n    function read(self: Self) -> T\ninterface J extends I[Int], I[Int]:\n    function test(self: Self)\n"},
        {"E_INTERFACE","interface I[T]:\n    function read(self: Self) -> T\ninterface J extends I[Int], I[Bool]:\n    function test(self: Self)\n"},
        {"E_INTERFACE","interface I[T]:\n    function read(self: Self) -> T\nfunction read[X: I[Int] & I[Int]](x: X):\n    pass\n"},
        {"E_INTERFACE","struct Box[T]:\n    value: T\ninterface I[T]:\n    function read(self: Self) -> T\nimpl[T] I[Int] for Box[T]:\n    function read(self: Self) -> T:\n        return self.value\n"},
        {"E_INTERFACE","struct Box[T]:\n    value: T\nextend[T] Box[T]:\n    function read(self: Self) -> T:\n        return self.value\nextend Box[Int]:\n    function read(self: Self) -> Int:\n        return self.value\n"},
        {"E_INFER","struct Box[T]:\n    value: T\nextend[T, U] Box[T]:\n    function read(self: Self) -> T:\n        return self.value\n"},
        {"E_NAME","struct Box[T]:\n    value: T\nextend[Self] Box[Self]:\n    function read(self: Self):\n        pass\n"},
        {"E_NAME","struct Box[T]:\n    value: T\ninterface I[T]:\n    function read(self: Self) -> T\nextend[T: I[U]] Box[T]:\n    function bad[U](self: Self, x: U) -> U:\n        return x\n"},
        {"E_INTERFACE","struct Box[T]:\n    value: T\ninterface I:\n    function read(self: Self) -> Int\nextend[T: I] Box[T]:\n    function read(self: Self) -> Int:\n        return self.value.read()\nfunction main() -> Int:\n    return Box(1).read()\n"},
        {"E_INTERFACE","struct Box[T]:\n    value: T\ninterface I:\n    function read(self: Self) -> Int\ninterface J:\n    function read(self: Self) -> Int\n    function other(self: Self) -> Int\nextend[T: I] Box[T]:\n    function read(self: Self) -> Int:\n        return self.value.read()\nimpl[T] J for Box[T]:\n    function other(self: Self) -> Int:\n        return 1\n"},
        {"E_INFER","interface Phantom[T]:\n    function ping(self: Self) -> Int\nextend Int:\n    function ping(self: Self) -> Int:\n        return self\nfunction f[X: Phantom[T], T](x: X) -> Int:\n    return x.ping()\nfunction main() -> Int:\n    return f(1)\n"},
        {"E_INFER","struct Box[T]:\n    value: T\nextend[T] Box[T]:\n    function make[U](x: U) -> U:\n        return x\nfunction main() -> Bool:\n    return Box::[Int].make::[Int, Bool](true)\n"},
    };
    for (auto [code,text]:failures) rejects(code,[&]{compile(text);});
}

void function_contracts() {
    auto source=R"LANG(function clamp(value: Int, low: Int, high: Int) -> Int:
    requires low <= high
    ensures low <= result and result <= high
    effects []
    if value < low:
        return low
    if value > high:
        return high
    return value
function omitted(flag: Bool):
    ensures flag
    pass
function wrong(x: Int) -> Int:
    ensures result > x
    return x
function select(flag: Bool) -> Int:
    ensures result > 0
    return match flag:
        case true:
            1
        case false:
            0
function maybe(flag: Bool) -> Result[Int, Bool]:
    if flag:
        return Ok(1)
    return Err(false)
function propagated(flag: Bool) -> Result[Int, Bool]:
    ensures flag
    val x = maybe(flag)?
    return Ok(x)
function asserted(x: Int) -> Int:
    assert x > 0, "positive\nvalue\0"
    return x
function checked_assert(flag: Bool) -> Result[Unit, Bool]:
    assert maybe(flag)? == 1
    return Ok(())
function shadow(x: Int) -> Int:
    ensures result == x
    val result = x
    do:
        val x = 99
        return result
function generic[T](x: T) -> T:
    ensures result == x
    return x
function main() -> (Int, Bool):
    return (clamp(42, 0, 10), generic(true))
)LANG";
    auto m=compile(source);
    check(interpret(m,"main").str()=="(10, true)","requires and ensures, generic contract");
    check(interpret(m,"clamp",{integer("-5"),integer("0"),integer("10")}).str()=="0","postcondition on early return");
    check(interpret(m,"shadow",{integer("7")}).str()=="7","ensures uses original parameters not body shadows");
    check(interpret(m,"omitted",{Value::boolean(true)})==Value::unit(),"postcondition on implicit Unit return");
    rejects("E_PRECONDITION",[&]{interpret(m,"clamp",{integer("5"),integer("10"),integer("0")});});
    rejects("E_POSTCONDITION",[&]{interpret(m,"omitted",{Value::boolean(false)});});
    rejects("E_POSTCONDITION",[&]{interpret(m,"wrong",{integer("1")});});
    rejects("E_POSTCONDITION",[&]{interpret(m,"select",{Value::boolean(false)});});
    rejects("E_POSTCONDITION",[&]{interpret(m,"propagated",{Value::boolean(false)});});
    check(interpret(m,"checked_assert",{Value::boolean(false)}).str()=="Result[Unit, Bool].Err(error = false)","assert may propagate before Boolean result");
    try {
        interpret(m,"asserted",{integer("0")});
        throw std::runtime_error("missing assertion failure");
    } catch (const Diagnostic& d) {
        check(d.code=="E_ASSERT" && std::string_view(d.what())==R"(assertion failed: positive\x0avalue\x00)",
              "static assertion message escapes diagnostic controls");
    }
    check(run(R"LANG(function danger() -> Bool:
    return (1 // 0) == 0
function main() -> Int:
    requires true or danger()
    ensures not false
    assert true and (not false)
    return 42
)LANG").str()=="42","proven resource-free short circuit checks elided");
    auto proven=compile("function main():\n    requires true\n    ensures true\n    assert not false\n");
    for (const auto& b:proven.function("main").blocks)
        for (const auto& op:b.instructions)
            check(op.op!=Op::Require && op.op!=Op::Ensure && op.op!=Op::Assert,"provably true contracts have no check op");
    check(run(R"LANG(struct Box[T]:
    value: T
interface Read[T]:
    function read(self: Self, fallback: T) -> T:
        ensures result == fallback
        effects []
impl[T] Read[T] for Box[T]:
    function read(self: Self, fallback: T) -> T:
        ensures result == fallback
        return fallback
function use[X: Read[T], T](x: X, fallback: T) -> T:
    return x.read(fallback)
function main() -> Int:
    return use(Box(1), 7)
)LANG").str()=="7","interface contract identity preserved through symbolic owner specialization");
    const std::vector<std::pair<std::string_view,std::string_view>> failures={
        {"E_TYPE","function f(x: Int):\n    requires x\n    pass\n"},
        {"E_TYPE","function f() -> Int:\n    ensures result\n    return 1\n"},
        {"E_NAME","function f(result: Int) -> Int:\n    ensures result > 0\n    return result\n"},
        {"E_NAME","function f[result](x: result) -> result:\n    ensures true\n    return x\n"},
        {"E_NAME","function f() -> Int:\n    ensures value > 0\n    val value = 1\n    return value\n"},
        {"E_SYNTAX","function f():\n    ensures true\n    requires true\n    pass\n"},
        {"E_SYNTAX","function f():\n    effects []\n    effects []\n    pass\n"},
        {"E_SYNTAX","function f():\n    pass\n    requires true\n"},
        {"E_SYNTAX","function f():\n    requires true\n"},
        {"E_CONTRACT","function f(x: Result[Bool, Bool]) -> Result[Unit, Bool]:\n    requires x?\n    return Ok(())\n"},
        {"E_TYPE","function f():\n    assert 1\n"},
        {"E_LITERAL","function f():\n    assert true, \"\\q\"\n"},
        {"E_LITERAL","function f():\n    assert true, \"\\012\"\n"},
        {"E_UNSUPPORTED","function f():\n    assert true, 42\n"},
        {"E_MUST_USE","function observe(x: Result[Int, Bool]) -> Bool:\n    ignore x\n    return true\nfunction f(x: Result[Int, Bool]):\n    requires observe(x)\n    pass\n"},
        {"E_INTERFACE","interface I:\n    function read(self: Self) -> Int:\n        ensures result > 0\nimpl I for Int:\n    function read(self: Self) -> Int:\n        return self\n"},
    };
    for (auto [code,text]:failures) rejects(code,[&]{compile(text);});
}

void refinements() {
    auto m=compile(R"LANG(type Byte = UInt[8]
type Identity[T] = T
type Maybe[T] = Option[T]
distinct type Percentage = Byte where 0 <= value and value <= 100
distinct type Token[T] = Identity[T]
struct Window:
    invariant start <= end
    var start: Int
    end: Int
    ready: Bool
    invariant ready and start >= -18446744073709551616
function main(raw: Byte) -> (Percentage, Percentage, Byte, Maybe[Int]):
    val p = Percentage(raw)
    val token = Token(123456789012345678901)
    return (p, 42 as Percentage, p as Byte, Some(token as Int))
function window(start: Int, end: Int, ready: Bool) -> Window:
    return Window(start, end, ready)
function update(window: Window, start: Int) -> Window:
    var copy = window
    copy.start = start
    return copy
)LANG");
    auto byte=Type::natural(8);
    auto valid=Value::integer(byte,llvm::APInt(8,99));
    auto invalid=Value::integer(byte,llvm::APInt(8,101));
    check(interpret(m,"main",{valid}).str()=="(Percentage(99), Percentage(42), 99, Option[Int].Some(value = 123456789012345678901))","transparent and distinct aliases");
    rejects("E_CONSTRAINT",[&]{interpret(m,"main",{invalid});});
    auto low=integer("-18446744073709551616"), high=integer("18446744073709551616");
    auto window=interpret(m,"window",{low,high,Value::boolean(true)});
    check(window.well_formed(),"arbitrary Int field invariant");
    rejects("E_INVARIANT",[&]{interpret(m,"window",{integer("-18446744073709551617"),high,Value::boolean(true)});});
    rejects("E_INVARIANT",[&]{interpret(m,"window",{high,low,Value::boolean(true)});});
    rejects("E_INVARIANT",[&]{interpret(m,"window",{low,high,Value::boolean(false)});});
    rejects("E_INVARIANT",[&]{interpret(m,"update",{window,integer("18446744073709551617")});});
    check(interpret(m,"update",{window,high}).elements[0]==high,"checked field replacement succeeds");
    const std::vector<std::pair<std::string_view,std::string_view>> failures={
        {"E_TYPE","type A = B\ntype B = A\n"},
        {"E_TYPE","type A[T] = T\nfunction f(x: A):\n    pass\n"},
        {"E_TYPE","distinct type A = Int\nfunction f(x: A) -> Int:\n    return x\n"},
        {"E_CONVERSION","distinct type P = UInt[8] where value <= 100\nfunction f(x: UInt[8]) -> P:\n    return x as P\n"},
        {"E_CONVERSION","distinct type P = UInt[8] where value <= 100\nfunction f() -> P:\n    return 101 as P\n"},
        {"E_CONSTRAINT","distinct type P = UInt[8] where value < 0\n"},
        {"E_UNSUPPORTED","distinct type P = UInt[8] where value == 1 or value == 2\n"},
        {"E_NAME","struct S:\n    x: Int\n    invariant missing > 0\n"},
        {"E_TYPE","struct S:\n    x: Int\n    y: UInt[8]\n    invariant x < y\n"},
        {"E_UNSUPPORTED","struct S:\n    x: Int\n    invariant x * x > 1\n"},
        {"E_MUST_USE","distinct type R = Result[Int, Bool]\nfunction f(x: R):\n    pass\n"},
    };
    for (auto [code,text]:failures) rejects(code,[&]{compile(text);});
    compile("distinct type R = Result[Int, Bool]\nfunction f(x: R):\n    ignore x as Result[Int, Bool]\n");
}

void checked_conversions() {
    auto m=compile(R"LANG(distinct type Nonnegative = Int where value >= 0
distinct type Below = Int where value < 18446744073709551616
distinct type Span = Int where -18446744073709551616 < value and value < 18446744073709551616
distinct type Unrestricted = Int where true
distinct type Percent = UInt[8] where value <= 100
function lower(x: Int) -> Nonnegative:
    return Nonnegative(x)
function upper(x: Int) -> Below:
    return Below(x)
function bounded(x: Int) -> Span:
    return Span(x)
function unrestricted(x: Int) -> Unrestricted:
    return x as Unrestricted
function known() -> Span:
    return -18446744073709551615 as Span
function percent(x: Int) -> Result[Percent, ConversionError]:
    return x.try_as::[Percent]()
function propagated(x: Int) -> Result[Int, ConversionError]:
    val p = x.try_as::[Percent]()?
    return Ok(((p as UInt[8]) as Int) + 1)
function narrow(x: Int) -> Result[Wrapping[Int[9]], ConversionError]:
    return x.try_as::[Wrapping[Int[9]]]()
function read(x: Result[Percent, ConversionError]) -> Int:
    return match x:
        case Ok(val p):
            (p as UInt[8]) as Int
        case Err(ConversionError.OutOfRange):
            -1
        case Err(ConversionError.ConstraintViolation):
            -2
)LANG");
    for (auto [fn,arg,expected]:std::vector<std::tuple<std::string_view,std::string_view,std::string_view>>{
        {"lower","0","Nonnegative(0)"},{"lower","18446744073709551616","Nonnegative(18446744073709551616)"},
        {"upper","-18446744073709551617","Below(-18446744073709551617)"},
        {"upper","18446744073709551615","Below(18446744073709551615)"},
        {"bounded","-18446744073709551615","Span(-18446744073709551615)"},
        {"unrestricted","-18446744073709551616","Unrestricted(-18446744073709551616)"},
        {"percent","42","Result[Percent, ConversionError].Ok(value = Percent(42))"},
        {"percent","101","Result[Percent, ConversionError].Err(error = ConversionError.ConstraintViolation)"},
        {"percent","256","Result[Percent, ConversionError].Err(error = ConversionError.OutOfRange)"},
        {"narrow","256","Result[Wrapping[Int[9]], ConversionError].Err(error = ConversionError.OutOfRange)"},
        {"narrow","-256","Result[Wrapping[Int[9]], ConversionError].Ok(value = -256)"},
        {"propagated","42","Result[Int, ConversionError].Ok(value = 43)"},
        {"propagated","101","Result[Int, ConversionError].Err(error = ConversionError.ConstraintViolation)"}
    }) check(interpret(m,fn,{integer(arg)}).str()==expected,"integer and distinct checked conversion");
    check(interpret(m,"known").str()=="Span(-18446744073709551615)","known arbitrary Int conversion");
    rejects("E_CONSTRAINT",[&]{interpret(m,"lower",{integer("-1")});});
    rejects("E_CONSTRAINT",[&]{interpret(m,"upper",{integer("18446744073709551616")});});
    rejects("E_CONSTRAINT",[&]{interpret(m,"bounded",{integer("-18446744073709551616")});});
    for (auto [x,expected]:std::vector<std::pair<std::string_view,std::string_view>>{{"42","42"},{"101","-2"},{"256","-1"}})
        check(interpret(m,"read",{interpret(m,"percent",{integer(x)})}).str()==expected,"Result error pattern");
    for (auto [code,source]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_CONSTRAINT","distinct type Empty = Int where value > 0 and value <= 0\n"},
        {"E_CONVERSION","distinct type Pos = Int where value > 0\nfunction f(x: Int) -> Pos:\n    return x as Pos\n"},
        {"E_CONVERSION","distinct type Pos = Int where value > 0\nfunction f() -> Pos:\n    return 0 as Pos\n"},
        {"E_INFER","function f(x: Int):\n    ignore x.try_as()\n"},
        {"E_INFER","function f(x: Int):\n    ignore x.try_as::[Int, Bool]()\n"},
        {"E_ARGUMENT","function f(x: Int):\n    ignore x.try_as::[Int](x)\n"},
        {"E_TYPE","function f(x: Int):\n    ignore x.try_as::[Bool]()\n"},
        {"E_MUST_USE","function f(x: Int):\n    x.try_as::[Int[8]]()\n"},
        {"E_TYPE","distinct type Flag = Bool\nfunction f(x: Int):\n    ignore x.try_as::[Flag]()\n"},
        {"E_NAME","enum ConversionError:\n    Other\n"},
    }) rejects(code,[&]{compile(source);});
    check(run(R"LANG(enum Problem:
    OutOfRange
function main() -> Problem:
    return OutOfRange
)LANG").str()=="Problem.OutOfRange","core conversion error does not pollute user variant names");
    check(run(R"LANG(function convert[T](x: Int) -> Result[T, ConversionError]:
    return x.try_as::[T]()
function main() -> Result[Int[8], ConversionError]:
    return convert::[Int[8]](42)
)LANG").str()=="Result[Int[8], ConversionError].Ok(value = 42)","generic target conversion");
}

void checked_construction() {
    auto m=compile(R"LANG(struct Window[T]:
    start: Int
    end: Int
    payload: T
    invariant 0 <= start and start <= end
distinct type Percent = UInt[8] where value <= 100
distinct type Positive = Int where value > 0
struct Empty:
    pass
struct Box[T]:
    item: T
function window(start: Int, end: Int) -> Result[Window[Bool], ConstructionError]:
    return Window.try_create(end = end, start = start, payload = true)
function explicit_window(start: Int, end: Int) -> Result[Window[Int], ConstructionError]:
    return Window::[Int].try_create(start, end, 123456789012345678901)
function infer(start: Int, end: Int) -> Result[Int, ConstructionError]:
    val x = Window.try_create(start, end, 42)?
    return Ok(x.payload)
function percent() -> Result[Percent, ConstructionError]:
    return Percent.try_create(101)
function positive(x: Int) -> Result[Positive, ConstructionError]:
    return Positive.try_create(x)
function empty() -> Result[Empty, ConstructionError]:
    return Empty.try_create()
function nested(x: Result[Int, Bool]) -> Result[Box[Result[Int, Bool]], ConstructionError]:
    return Box.try_create(x)
function classify(x: Int, y: Int) -> Int:
    return match window(x, y):
        case Ok(val w):
            w.end - w.start
        case Err(ConstructionError.InvariantViolation):
            -1
        case Err(ConstructionError.ConstraintViolation):
            -2
function danger() -> Int:
    return 1 // 0
function assertion() -> Int:
    assert false
    return 0
function ordered() -> Result[Window[Bool], ConstructionError]:
    return Window.try_create(end = danger(), start = assertion(), payload = false)
)LANG");
    auto pair=[](int a,int b){return std::vector<Value>{integer(std::to_string(a)),integer(std::to_string(b))};};
    check(interpret(m,"window",pair(1,2)).str()=="Result[Window[Bool], ConstructionError].Ok(value = Window[Bool](start = 1, end = 2, payload = true))","named checked generic constructor");
    check(interpret(m,"window",pair(2,1)).str()=="Result[Window[Bool], ConstructionError].Err(error = ConstructionError.InvariantViolation)","invariant failure as Result");
    check(interpret(m,"explicit_window",pair(1,2)).str()=="Result[Window[Int], ConstructionError].Ok(value = Window[Int](start = 1, end = 2, payload = 123456789012345678901))","explicit checked generic constructor");
    check(interpret(m,"infer",pair(1,2)).str()=="Result[Int, ConstructionError].Ok(value = 42)","checked constructor propagates");
    check(interpret(m,"infer",pair(2,1)).str()=="Result[Int, ConstructionError].Err(error = ConstructionError.InvariantViolation)","checked constructor Err propagation");
    check(interpret(m,"percent").str()=="Result[Percent, ConstructionError].Err(error = ConstructionError.ConstraintViolation)","fixed distinct constructor reports error");
    check(interpret(m,"positive",{integer("123456789012345678901")}).str()=="Result[Positive, ConstructionError].Ok(value = Positive(123456789012345678901))","arbitrary distinct");
    check(interpret(m,"positive",{integer("0")}).str()=="Result[Positive, ConstructionError].Err(error = ConstructionError.ConstraintViolation)","arbitrary distinct Err");
    check(interpret(m,"empty").str()=="Result[Empty, ConstructionError].Ok(value = Empty())","empty product checked");
    auto nested=Value::variant(m.function("nested").parameters[0].type,0,{integer("42")});
    check(interpret(m,"nested",{nested}).elements[0].elements[0]==nested,"infallible wrapper retains nested Result");
    check(interpret(m,"classify",pair(1,2)).str()=="1" && interpret(m,"classify",pair(2,1)).str()=="-1","typed error match");
    rejects("E_DIVIDE_ZERO",[&]{interpret(m,"ordered");});
    for (auto [code,text]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_ARGUMENT","struct W:\n    a: Int\nfunction f():\n    ignore W.try_create()\n"},
        {"E_ARGUMENT","struct W:\n    a: Int\nfunction f():\n    ignore W.try_create(b = 1)\n"},
        {"E_TYPE","struct W:\n    a: Int\nfunction f():\n    ignore W.try_create(true)\n"},
        {"E_MUST_USE","struct W:\n    a: Int\nfunction f():\n    W.try_create(1)\n"},
        {"E_MUST_USE","struct W[T]:\n    item: T\n    a: Int\n    invariant a > 0\nfunction f(x: Result[Int, Bool]):\n    ignore W.try_create(x, 1)\n"},
        {"E_INTERFACE","struct W:\n    a: Int\nextend W:\n    function try_create(x: Int) -> W:\n        return W(x)\n"},
        {"E_INTERFACE","distinct type P = Int\nextend P:\n    function try_create(x: Int) -> P:\n        return P(x)\n"},
        {"E_NAME","enum ConstructionError:\n    Other\n"},
        {"E_INFER","struct W[T]:\n    a: T\nfunction f():\n    ignore W::[Int].try_create::[Int](1)\n"},
    }) rejects(code,[&]{compile(text);});
}

void text_bytes() {
    auto m=compile(R"LANG(function greet(name: Text) -> Text:
    return "Привет, " + name + " 🌍"
function literals() -> (Text, Bytes, Text, Text):
    return ("\xE9\u{1f600}\0", b"\xe9\0", r"\n", """a
b""")
function measure(value: Text) -> (UInt[64], UInt[64], Bytes):
    return (value.byte_length(), value.scalar_length(), value.encode_utf8())
function decode(value: Bytes) -> Result[Text, EncodingError]:
    return value.decode_utf8()
function classify(value: Text) -> Int:
    return match value:
        case "é":
            1
        case "e\u{301}":
            2
        case _:
            0
function append(value: Text) -> Text:
    var result = value
    result += "!"
    return result
function order(a: Bytes, b: Bytes) -> Bool:
    return a < b
)LANG");
    auto text=[](std::string data){return Value::blob(Type::text(),std::move(data));};
    auto bytes=[](std::string data){return Value::blob(Type::bytes(),std::move(data));};
    check(interpret(m,"greet",{text("мир")})==text("Привет, мир 🌍"),"UTF-8 source literal and input");
    auto l=interpret(m,"literals");
    check(l.elements[0]==text(std::string("é😀\0",7)) && l.elements[1]==bytes(std::string("\xe9\0",2)) &&
        l.elements[2]==text("\\n") && l.elements[3]==text("a\nb"),"Text scalar escapes, Bytes escapes, raw and triple");
    auto measured=interpret(m,"measure",{text("é😀")});
    check(measured.elements[0].bits.getZExtValue()==6 && measured.elements[1].bits.getZExtValue()==2 &&
          measured.elements[2]==bytes("é😀"),"byte and scalar lengths distinct");
    check(interpret(m,"decode",{bytes("é😀")}).elements[0]==text("é😀"),"explicit valid decoding");
    for (auto invalid:{std::string("\xff"),std::string("\xc0\xaf"),std::string("\xed\xa0\x80"),std::string("\xf4\x90\x80\x80"),std::string("\xe2\x82")})
        check(!interpret(m,"decode",{bytes(invalid)}).bits.isZero(),"malformed UTF-8 is typed Err");
    auto bad_offset=interpret(m,"decode",{bytes("abc\xff")});
    check(bad_offset.elements[0].elements[0].bits.getZExtValue()==3,"UTF-8 error byte offset");
    check(interpret(m,"classify",{text("é")}).str()=="1" &&
        interpret(m,"classify",{text("e\xcc\x81")}).str()=="2","no implicit normalization");
    check(interpret(m,"append",{text("a")})==text("a!"),"Text compound assignment");
    check(interpret(m,"order",{bytes("\x7f"),bytes("\xff")})==Value::boolean(true),"unsigned byte order");
    check(frontend::parse_blob_literal(l.elements[0].str(),"literal")==l.elements[0] &&
        frontend::parse_blob_literal(l.elements[1].str(),"literal")==l.elements[1],"canonical blob printing roundtrip");
    for (auto [code,source]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_LITERAL",R"LANG(function main() -> Bytes:
    return b"é"
)LANG"},
        {"E_LITERAL",R"LANG(function main() -> Bytes:
    return b"\u{61}"
)LANG"},
        {"E_LITERAL",R"LANG(function main() -> Text:
    return "\u{d800}"
)LANG"},
        {"E_LITERAL",R"LANG(function main() -> Text:
    return "\u{110000}"
)LANG"},
        {"E_LITERAL",R"LANG(function main() -> Text:
    return "\012"
)LANG"},
        {"E_TYPE",R"LANG(function main() -> Text:
    return "a" + b"a"
)LANG"},
        {"E_TYPE",R"LANG(function main() -> Bool:
    return "a" == b"a"
)LANG"},
        {"E_TYPE",R"LANG(function main() -> Text:
    return "a" * 2
)LANG"},
        {"E_NAME",R"LANG(function main() -> UInt[64]:
    return b"a".scalar_length()
)LANG"},
        {"E_MUST_USE",R"LANG(function main():
    b"a".decode_utf8()
)LANG"},
        {"E_INTERFACE",R"LANG(extend Text:
    function byte_length(self: Self) -> UInt[64]:
        return 0 as UInt[64]
)LANG"},
    }) rejects(code,[&]{compile(source);});
    auto limits=frontend::Limits{};limits.numeric.blob_bytes=2;
    rejects("E_LIMIT",[&]{compile("function main() -> Text:\n    return \"abc\"\n",limits);});
}

void characters_sequences() {
    auto m=compile(R"LANG(function chars() -> (Char, Char, Char, Char, Char, UInt[32], Text):
    return ('é', '\u{1f600}', '\0', '\'', '\\', '😀'.code_point(), '😀'.to_text())
function index(s: Text, i: Int) -> Char:
    return s[i]
function get(s: Text, i: Int) -> Option[Char]:
    return s.get(i)
function byte_at(s: Bytes, i: Int) -> UInt[8]:
    return s[i]
function cut(s: Text, a: Int, b: Int, step: Int) -> Text:
    return s[a:b:step]
function defaults(s: Text) -> (Text, Text, Text, Text, Text):
    return (s[:], s[1:], s[:2], s[::2], s[::-1])
function safe(s: Text, a: Int, b: Int, step: Int) -> Result[Text, SequenceError]:
    return s.try_slice(a, b, step)
function safe_two(s: Text) -> Result[Text, SequenceError]:
    return s.try_slice(0, 1)
function byte_cut(s: Bytes) -> Bytes:
    return s[::-1]
function scalar(n: Int) -> Result[Char, ConversionError]:
    return n.try_as::[Char]()
function classify(c: Char) -> Bool:
    return match c:
        case 'é':
            true
        case _:
            false
function ordered(a: Char, b: Char) -> Bool:
    return a < b
function generic[T](x: T) -> T:
    return x
function grouped(s: Text) -> Char:
    return s[(generic::[Int](1))]
)LANG");
    auto text=[](std::string s){return Value::blob(Type::text(),std::move(s));};
    auto chars=interpret(m,"chars");
    check(chars.elements[0]==Value::character(0xe9) && chars.elements[1]==Value::character(0x1f600) &&
        chars.elements[2]==Value::character(0) && chars.elements[3]==Value::character('\'') &&
        chars.elements[4]==Value::character('\\') && chars.elements[5].bits.getZExtValue()==0x1f600 &&
        chars.elements[6]==text("😀"),"Char scalar escapes and explicit conversions");
    for (unsigned i=0;i<5;++i)
        check(frontend::parse_blob_literal(chars.elements[i].str(),"char literal")==chars.elements[i],"Char printing roundtrip");
    auto source=text("aé😀b");
    auto ix=[&](std::string_view n){return std::vector<Value>{source,integer(n)};};
    check(interpret(m,"index",ix("2"))==Value::character(0x1f600),"Text indexing by scalar");
    check(interpret(m,"get",ix("1")).elements[0]==Value::character(0xe9),"fallible index Some");
    for (auto n:{"-1","4","1844674407370955161600000"}) {
        check(interpret(m,"get",ix(n)).bits.isZero(),"invalid index None");
        rejects("E_INDEX",[&]{interpret(m,"index",ix(n));});
    }
    check(interpret(m,"byte_at",{Value::blob(Type::bytes(),"\xff"),integer("0")}).str()=="255","Bytes returns unsigned byte");
    auto defaults=interpret(m,"defaults",{source}).elements;
    check(defaults==std::vector<Value>{source,text("é😀b"),text("aé"),text("a😀"),text("b😀éa")},"slice omissions and reverse");
    for (auto [a,b,step,expected]:std::vector<std::tuple<std::string_view,std::string_view,std::string_view,std::string_view>>{
        {"1","4","2","éb"},{"3","0","-2","bé"},{"0","4","184467440737095516160","a"},
        {"3","0","-184467440737095516160","b"},{"4","0","1",""},{"2","2","1",""}
    }) {
        auto args=std::vector<Value>{source,integer(a),integer(b),integer(step)};
        check(interpret(m,"cut",args).data==expected,"checked slice oracle");
        check(interpret(m,"safe",args).elements[0].data==expected,"fallible slice Ok");
    }
    auto zero=std::vector<Value>{source,integer("0"),integer("4"),integer("0")};
    rejects("E_SLICE",[&]{interpret(m,"cut",zero);});
    check(interpret(m,"safe",zero).elements[0].bits.getZExtValue()==1,"zero step typed error");
    auto invalid=std::vector<Value>{source,integer("-1"),integer("4"),integer("1")};
    rejects("E_INDEX",[&]{interpret(m,"cut",invalid);});
    check(interpret(m,"safe",invalid).elements[0].bits.isZero(),"bounds typed error");
    check(interpret(m,"safe_two",{source}).elements[0]==text("a"),"default step for safe slice");
    check(interpret(m,"byte_cut",{Value::blob(Type::bytes(),std::string("a\0\xff",3))}).data==std::string("\xff\0a",3),"binary reverse preserves NUL");
    for (auto n:{"0","55295","57344","1114111"}) check(interpret(m,"scalar",{integer(n)}).bits.isZero(),"valid codepoint");
    for (auto n:{"-1","55296","57343","1114112","18446744073709551616"}) check(!interpret(m,"scalar",{integer(n)}).bits.isZero(),"invalid codepoint");
    check(interpret(m,"classify",{Value::character(0xe9)})==Value::boolean(true),"Char literal pattern");
    check(interpret(m,"ordered",{Value::character(0xe9),Value::character(0x1f600)})==Value::boolean(true),"codepoint order");
    check(interpret(m,"grouped",{source})==Value::character(0xe9),"grouped specialization in index");
    check(run("function main() -> Text:\r\n    return \"\"\"a\r\nb\"\"\"\r\n").data=="a\nb","CRLF normalized inside triple literal");
    check(run(R"LANG(function main() -> Text:
    return "\u{202e}\u{feff}\x85"
)LANG").str()=="\"\\u{202e}\\u{feff}\\x85\"","forbidden source scalars can be data and print escaped");
    for (auto [source,position]:std::vector<std::pair<std::string,int>>{
        {"''",1},{"'é😀'",3},{"'e\\u{301}'",2},{"'\\u{1f600}x'",10}}) {
        try {
            frontend::parse_blob_literal(source,"char.lsyn");
            check(false,"expected exact Char literal diagnostic");
        } catch (const Diagnostic& error) {
            check(error.code=="E_LITERAL" && error.span.begin==static_cast<std::size_t>(position),
                "Char empty/second scalar byte location");
        }
    }
    for (auto [code,source_text]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_LITERAL","function main() -> Char:\n    return ''\n"},
        {"E_LITERAL","function main() -> Char:\n    return 'e\\u{301}'\n"},
        {"E_LITERAL","function main() -> Char:\n    return '\\u{d800}'\n"},
        {"E_TYPE","function main() -> Char:\n    return \"a\"[true]\n"},
        {"E_TYPE","function main() -> Text:\n    return \"a\"[():]\n"},
        {"E_TYPE","function main() -> Char:\n    return 'a' + 'b'\n"},
        {"E_TYPE","function main() -> Bool:\n    return 'a' == 97\n"},
        {"E_MUST_USE","function main():\n    \"a\".try_slice(0, 1)\n"},
        {"E_SYNTAX","function id[T](x: T) -> T:\n    return x\nfunction main() -> Char:\n    return \"a\"[id::[Int](0)]\n"},
        {"E_SYNTAX","function main() -> Text:\n    return \"a\"[:::]\n"},
        {"E_SYNTAX","function main() -> Text:\n    return \"\u202e\"\n"},
        {"E_SYNTAX","function main() -> Text:\n    return \"\ufeff\"\n"},
        {"E_SYNTAX","function main() -> Text:\n    return \"\u0085\"\n"},
        {"E_SYNTAX","function main() -> Text:\n    return \"\"\"a\rb\"\"\"\n"},
    }) rejects(code,[&]{compile(source_text);});
}

void arrays() {
    auto m=compile(R"LANG(type Pair[T] = Array[T, 2]
struct Container[T]:
    items: Pair[T]
function make(x: Int) -> Array[Int, 3]:
    return Array(x, x + 1, x + 2)
function explicit() -> Array[Char, 2]:
    return Array::[Char, 2]('é', '😀')
function first[T](items: Pair[T], i: UInt[8]) -> T:
    return items[i]
function generic(i: UInt[8]) -> Char:
    return first(Container(Array('é', '😀')).items, i)
function empty() -> Array[Int, 0]:
    return Array()
function filled(x: Int) -> Array[Int, 3]:
    return array.fill(x, 1 + 2)
function length(a: Array[Text, 2]) -> UInt[64]:
    return a.length()
function pick(a: Pair[Int], i: Int) -> Option[Int]:
    return a.get(i)
function equal(a: Pair[Text], b: Pair[Text]) -> Bool:
    return a == b
function nested(a: Array[Pair[Int], 2], i: Int, j: Int) -> Int:
    return a[i][j]
function inferred() -> Array[Bool, 2]:
    val values = Array(true, false)
    return values
function use_result(a: Array[Result[Int, ConversionError], 1]) -> Result[Int, ConversionError]:
    val value = a[0]
    ignore a
    return value
)LANG");
    const auto type=Type::array(Type::big_integer(),3);
    check(interpret(m,"make",{integer("10")})==Value::array(type,{integer("10"),integer("11"),integer("12")}),"contextual array constructor");
    auto chars=interpret(m,"explicit");
    check(chars.elements==std::vector<Value>{Value::character(233),Value::character(0x1f600)},"explicit array specialization");
    check(interpret(m,"generic",{Value::integer(Type::natural(8),llvm::APInt(8,1))})==chars.elements[1],"generic alias/struct inference with array extent");
    check(interpret(m,"empty").elements.empty(),"empty context");
    check(interpret(m,"filled",{integer("123")})==Value::array(type,{integer("123"),integer("123"),integer("123")}),"compile-time array fill");
    check(interpret(m,"inferred").elements==std::vector<Value>{Value::boolean(true),Value::boolean(false)},"inferred homogeneous array");
    auto pair=Type::array(Type::big_integer(),2);
    auto values=Value::array(pair,{integer("42"),integer("43")});
    for (auto i:{"-1","2","18446744073709551616"}) check(interpret(m,"pick",{values,integer(i)}).bits.isZero(),"checked array get None");
    check(interpret(m,"pick",{values,integer("1")}).elements[0]==integer("43"),"array get Some");
    auto matrix=Value::array(Type::array(pair,2),{values,values});
    check(interpret(m,"nested",{matrix,integer("1"),integer("0")})==integer("42"),"nested array dynamic indexing");
    auto label=Value::blob(Type::text(),"é");
    auto tp=Value::array(Type::array(Type::text(),2),{label,label});
    check(interpret(m,"length",{tp}).str()=="2" && interpret(m,"equal",{tp,tp})==Value::boolean(true),"length and deep equality");
    for (auto [code,source]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_ARGUMENT","function main() -> Array[Int, 2]:\n    return Array(1)\n"},
        {"E_ARGUMENT","function main() -> Array[Int, 2]:\n    return Array::[Int, 2](a = 1, b = 2)\n"},
        {"E_TYPE","function main() -> Array[Int, 2]:\n    return Array(1, true)\n"},
        {"E_TYPE","function main() -> Array[Int, 2]:\n    return Array::[Int, 1](1)\n"},
        {"E_INFER","function main():\n    val a = Array()\n"},
        {"E_TYPE","function main(n: Int) -> Array[Int, 2]:\n    return array.fill(1, n)\n"},
        {"E_ARGUMENT","function main() -> Array[Int, 0]:\n    return array.fill(1, -1)\n"},
        {"E_MUST_USE","function main(x: Result[Int, ConversionError]) -> Array[Result[Int, ConversionError], 0]:\n    return array.fill(x, 0)\n"},
        {"E_TYPE","function main(a: Array[Int, 1]) -> Int:\n    return a[true]\n"},
        {"E_LIMIT","function main(a: Array[Int, 4294967296]):\n    pass\n"},
        {"E_LIMIT","function main():\n    ignore array.fill(0, 4294967296)\n"},
        {"E_ARGUMENT","function main(a: Array[Int, -1]):\n    pass\n"},
        {"E_INTERFACE","extend Array[Int, 2]:\n    function length(self: Self) -> UInt[64]:\n        return 0 as UInt[64]\n"},
        {"E_MUST_USE","function main(a: Array[Result[Int, ConversionError], 1]):\n    pass\n"},
        {"E_MUST_USE","function main(a: Array[Result[Int, ConversionError], 1]) -> Result[Int, ConversionError]:\n    return a[0]\n"},
    }) rejects(code,[&]{compile(source);});
}

void contextual_literals() {
    const char* source=R"LANG(struct Counter:
    var sequence: Wrapping[UInt[8]]
function step(value: Wrapping[UInt[8]]) -> Wrapping[UInt[8]]:
    var stats = Counter(value)
    stats.sequence += 1
    return stats.sequence
function main() -> (Wrapping[UInt[8]], UInt[8], Int[8], Bool, UInt[8]):
    var sequence: Wrapping[UInt[8]] = 255
    sequence += 1
    val small: UInt[8] = 3
    return (sequence, small + 2, -128, 2 < small, 2 + small)
function pass_through(a: UInt[8]) -> UInt[8]:
    return a
function call() -> UInt[8]:
    return pass_through(42)
function choose[T](a: T, b: T) -> T:
    return a
function infer_after(x: UInt[8]) -> UInt[8]:
    val a = choose(42, x)
    return a
function infer_before(x: UInt[8]) -> UInt[8]:
    val a = choose(x, 42)
    return a
function infer_default() -> Int:
    val a = choose(1, 2)
    return a
function literal_pipe() -> UInt[8]:
    return 42 |> pass_through
)LANG";
    auto m=compile(source);
    auto values=interpret(m,"main").elements;
    check(values[0].str()=="0" && values[1].str()=="5" && values[2].str()=="-128" &&
        values[3].bits.isOne() && values[4].str()=="5","contextual literal arithmetic and signed bound");
    check(interpret(m,"call").str()=="42","contextual literal in call");
    auto fixed=Value::integer(Type::natural(8),llvm::APInt(8,7));
    check(interpret(m,"infer_after",{fixed}).str()=="42" && interpret(m,"infer_before",{fixed}).str()=="7",
        "generic literal context is independent of argument order");
    check(interpret(m,"infer_default").str()=="1","unconstrained generic literals still default to Int");
    check(interpret(m,"literal_pipe").str()=="42","literal pipe input receives known stage context");
    auto wrapping=Type::natural(8,OverflowPolicy::Wrapping);
    check(interpret(m,"step",{Value::integer(wrapping,llvm::APInt(8,255))}).str()=="0","contextual compound assignment policy");
    for (auto [code,source]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_LITERAL","function main() -> Wrapping[UInt[8]]:\n    return 256\n"},
        {"E_LITERAL","function main() -> UInt[8]:\n    return -1\n"},
        {"E_LITERAL","function main() -> Int[8]:\n    return -129\n"},
        {"E_TYPE","function main(a: Int) -> Int[8]:\n    return a\n"},
        {"E_TYPE","function main(a: UInt[8], b: UInt[16]) -> UInt[8]:\n    return a + b\n"},
        {"E_TYPE","function main(a: UInt[8], b: Int) -> UInt[8]:\n    return a + b\n"},
    }) rejects(code,[&]{compile(source);});
}

void pattern_ergonomics() {
    auto m=compile(R"LANG(function choose(value: (Int, Int), expected: Int) -> Int:
    effects []
    return match value:
        case (=expected, expected):
            expected
        case (left, right):
            left + right
function read(value: Option[Int]) -> Int:
    return match value:
        case Some(number):
            number
        case None:
            0
)LANG");
    check(interpret(m,"choose",{Value::tuple({integer("42"),integer("7")}),integer("42")}).str()=="7",
        "explicit value pattern resolves outer binding before bare capture");
    check(interpret(m,"choose",{Value::tuple({integer("2"),integer("7")}),integer("42")}).str()=="9","value pattern mismatch");
    auto option=Type::option(Type::big_integer());
    check(interpret(m,"read",{Value::variant(option,1,{integer("8")})}).str()=="8","bare payload capture");
    check(interpret(m,"read",{Value::variant(option,0,{})}).str()=="0","bare nullary constructor");
    rejects("E_NAME",[&]{compile("function main(x: (Int, Int)) -> Int:\n    return match x:\n        case (a, a):\n            a\n");});
    rejects("E_NAME",[&]{compile("function main(x: Int) -> Int:\n    return match x:\n        case =missing:\n            1\n        case _:\n            0\n");});
    rejects("E_MATCH",[&]{compile("function main(x: Int, y: Int) -> Int:\n    return match x:\n        case =y:\n            1\n");});
}

void sequence_coverage() {
    // At most two positions at either end are inspected. Enumerating all
    // Boolean lists of lengths 0..4 includes every possible overlap.
    struct Shape { const char* text; bool (*accepts)(unsigned,unsigned); };
    const Shape patterns[]={
        {"[_]",[](unsigned n,unsigned){return n==1;}},
        {"[_, _]",[](unsigned n,unsigned){return n==2;}},
        {"[true, *_]",[](unsigned n,unsigned x){return n && (x&1);}},
        {"[false, *_]",[](unsigned n,unsigned x){return n && !(x&1);}},
        {"[*_, true]",[](unsigned n,unsigned x){return n && (x>>(n-1));}},
        {"[*_, false]",[](unsigned n,unsigned x){return n && !(x>>(n-1));}},
        {"[true, false, *_]",[](unsigned n,unsigned x){return n>=2 && (x&3)==1;}},
        {"[*_, false, true]",[](unsigned n,unsigned x){return n>=2 && (x>>(n-2))==2;}},
        {"[true, *_, true]",[](unsigned n,unsigned x){return n>=2 && (x&1) && (x>>(n-1));}},
        {"[_, *_, _]",[](unsigned n,unsigned){return n>=2;}}
    };
    for (auto a:patterns) for (auto b:patterns) {
        bool reachable=false,complete=true;
        for (unsigned n=1;n<=4;++n) for (unsigned x=0;x<(1u<<n);++x) {
            if (a.accepts(n,x)) continue;
            if (b.accepts(n,x)) reachable=true;
            else complete=false;
        }
        auto source=std::string("function main(xs: List[Bool]) -> Int:\n    return match xs:\n        case []:\n            0\n        case ")+
            a.text+":\n            1\n        case "+b.text+":\n            2\n";
        if (!reachable) rejects("E_PATTERN",[&]{compile(source);});
        else if (!complete) rejects("E_MATCH",[&]{compile(source);});
        else {
            auto m=compile(source);
            for (unsigned n=0;n<=4;++n) for (unsigned x=0;x<(1u<<n);++x) {
                std::vector<Value> items;
                for (unsigned i=0;i<n;++i) items.push_back(Value::boolean((x>>i)&1));
                auto xs=Value::list(Type::list(Type::boolean()),std::move(items));
                check(interpret(m,"main",{xs}).str()==(!n?"0":a.accepts(n,x)?"1":"2"),"sequence coverage and execution disagree");
            }
        }
    }
}

void pipeline_ergonomics() {
    auto m=compile(R"LANG(function inc(x: Int) -> Int:
    return x + 1
function subtract(a: Int, b: Int) -> Int:
    return a - b
function id[T](x: T) -> T:
    return x
function run(value: Int) -> (Int, Int, Int, Int, Int):
    val it = 100
    return (value |> inc, value |> subtract(10, it), value |> subtract(b = it, a = 10),
            value |> subtract(it, (it)), value |> id::[Int] |> inc)
function parse(n: Int) -> Result[Int, ConversionError]:
    if n < 0:
        return Err(ConversionError.OutOfRange)
    return Ok(n)
function checked(n: Int) -> Result[Int, ConversionError]:
    val value = n |> parse? |> inc
    return Ok(value)
function input() -> Int:
    assert false, "input first"
    return 1
function extra() -> Int:
    assert false, "extra second"
    return 2
function order() -> Int:
    return input() |> subtract(extra(), it)
)LANG");
    auto r=interpret(m,"run",{integer("3")}).elements;
    check(r==std::vector<Value>{integer("4"),integer("7"),integer("7"),integer("-97"),integer("4")},
        "bare and explicit positions, named arguments, ordinary lexical it in grouping");
    check(interpret(m,"checked",{integer("3")}).elements[0]==integer("4"),"stage propagation success");
    check(!interpret(m,"checked",{integer("-1")}).bits.isZero(),"stage propagation error");
    try {interpret(m,"order");check(false,"expected pipeline input failure");}
    catch (const Diagnostic& d) {check(d.code=="E_ASSERT" && std::string(d.what()).find("input first")!=std::string::npos,
        "input evaluated before earlier written extra argument");}
    for (auto source:{
        "function f(x: Int) -> Int:\n    return x\nfunction main() -> Int:\n    return 1 |> f()\n",
        "function f(x: Int) -> Int:\n    return x\nfunction main() -> Int:\n    return 1 |> f(it, it)\n",
        "function f(x: Int) -> Int:\n    return x\nfunction main() -> Int:\n    return 1 |> f(2)\n",
        "function f(x: Bool) -> Bool:\n    return x\nfunction main() -> Bool:\n    return true and false |> f\n"
    }) rejects("E_SYNTAX",[&]{compile(source);});
}

void indexed_assignment() {
    auto m=compile(R"LANG(struct Row:
    var value: Int
    tag: Text
struct Table:
    var rows: Array[Row, 2]
function update(a: Array[Int, 2], i: Int, n: Int) -> Array[Int, 2]:
    var values = a
    values[i] += n
    return values
function nested(a: Table, i: UInt[8], n: Int) -> Table:
    var table = a
    table.rows[i].value += n
    return table
function matrix(a: Array[Array[Int, 2], 2], i: Int, j: Int, n: Int) -> Array[Array[Int, 2], 2]:
    var values = a
    values[i][j] = n
    return values
function index(i: Int) -> Result[Int, ConversionError]:
    if i < 0:
        return Err(ConversionError.OutOfRange)
    return Ok(i)
function rhs(n: Int) -> Result[Int, ConversionError]:
    if n < 0:
        return Err(ConversionError.ConstraintViolation)
    return Ok(n)
function checked(a: Array[Int, 2], i: Int, n: Int) -> Result[Array[Int, 2], ConversionError]:
    var values = a
    values[index(i)?] = rhs(n)?
    return Ok(values)
function fail_rhs() -> Int:
    assert false, "rhs executed"
    return 1
function before_rhs(a: Array[Int, 2], i: Int) -> Array[Int, 2]:
    var values = a
    values[i] = fail_rhs()
    return values
function identity[T](x: T) -> T:
    return x
function generic[T](a: Array[T, 2], n: T) -> Array[T, 2]:
    var values = a
    values[(identity::[UInt[8]](1))] = n
    return values
function replace_char() -> Array[Char, 2]:
    return generic(Array('a', 'b'), '😀')
)LANG");
    auto pair=Type::array(Type::big_integer(),2);
    auto values=Value::array(pair,{integer("10"),integer("20")});
    auto changed=interpret(m,"update",{values,integer("1"),integer("2")});
    check(changed.elements[1]==integer("22") && values.elements[1]==integer("20"),"array update uses value semantics");
    auto matrix=Value::array(Type::array(pair,2),{values,values});
    auto updated=interpret(m,"matrix",{matrix,integer("1"),integer("0"),integer("99")});
    check(updated.elements[0]==values && updated.elements[1].elements[0]==integer("99"),"nested array path");
    auto table=m.function("nested").parameters[0].type;
    auto rows=table.elements[0];
    auto row=Value::product(rows.elements[0],{integer("10"),Value::blob(Type::text(),"keep")});
    auto input=Value::product(table,{Value::array(rows,{row,row})});
    auto result=interpret(m,"nested",{input,Value::integer(Type::natural(8),llvm::APInt(8,1)),integer("32")});
    check(result.elements[0].elements[1].elements[0]==integer("42") &&
        result.elements[0].elements[1].elements[1].data=="keep","field and index path");
    check(interpret(m,"replace_char").elements[1]==Value::character(0x1f600),"index expression specialization");
    auto good=interpret(m,"checked",{values,integer("0"),integer("9")});
    check(good.bits.isZero() && good.elements[0].elements[0]==integer("9"),"checked assignment succeeds");
    for (auto i:{"-1","2","1844674407370955161600000"}) {
        rejects("E_INDEX",[&]{interpret(m,"before_rhs",{values,integer(i)});});
    }
    rejects("E_ASSERT",[&]{interpret(m,"before_rhs",{values,integer("0")});});
    auto bad_index=interpret(m,"checked",{values,integer("-1"),integer("-2")});
    auto bad_rhs=interpret(m,"checked",{values,integer("1"),integer("-2")});
    check(!bad_index.bits.isZero() && bad_index.elements[0].bits.isZero() &&
        !bad_rhs.bits.isZero() && !bad_rhs.elements[0].bits.isZero(),"index and RHS propagation keep primary error");
    rejects("E_INDEX",[&]{interpret(m,"checked",{values,integer("2"),integer("-2")});});
    for (auto [code,source]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_MUTABILITY","function f(a: Array[Int, 2]):\n    val copy = a\n    copy[0] = 1\n"},
        {"E_TYPE","function f(a: Text):\n    var copy = a\n    copy[0] = 'a'\n"},
        {"E_TYPE","function f(a: Array[Int, 2]):\n    var copy = a\n    copy[true] = 1\n"},
        {"E_TYPE","function f(a: Array[Int, 2]):\n    var copy = a\n    copy[0] = true\n"},
        {"E_MUTABILITY","struct Box:\n    data: Array[Int, 2]\nfunction f(a: Box):\n    var copy = a\n    copy.data[0] = 1\n"},
        {"E_SYNTAX","function id[T](x: T) -> T:\n    return x\nfunction f(a: Array[Int, 2]):\n    var copy = a\n    copy[id::[Int](0)] = 1\n"},
        {"E_UNSUPPORTED","function f(a: Array[Int, 2]):\n    var copy = a\n    copy[0:1] = a\n"},
        {"E_MUST_USE","function f(a: Array[Result[Int, ConversionError], 2]):\n    var copy = a\n    copy[0] = Ok(1)\n    ignore copy\n"},
    }) rejects(code,[&]{compile(source);});
}

void mean_contract() {
    auto m=compile(R"LANG(
struct Accumulator:
    total: Int
    count: Int
    invariant count >= 0

struct Mean:
    numerator: Int
    denominator: Int
    invariant denominator > 0

function mean(stats: Accumulator) -> Option[Mean]:
    effects []
    if stats.count == 0:
        return None
    return Some(Mean(numerator = stats.total, denominator = stats.count))

function main() -> Bool:
    assert mean(Accumulator(total = 0, count = 0)) == None
    return mean(Accumulator(total = 12 + -4, count = 2)) == Some(Mean(numerator = 8, denominator = 2))
)LANG");
    check(interpret(m,"main")==Value::boolean(true),"empty and non-reduced mean contract");
}
void dynamic_lists() {
    auto m=compile(R"LANG(
function identity[T](value: T) -> T:
    return value

function idx(value: Int) -> Int:
    return value

function main(input: List[Int], index: Int, delta: Int) -> List[Int]:
    var values = input
    values[idx(index)] += delta
    values.append(100)
    return identity(values)

function empty() -> List[Text]:
    return []

function fixed(n: UInt[8]) -> List[UInt[8]]:
    return [1, n, 3]

function explicit_type() -> List[UInt[8]]:
    return List::[UInt[8]](1, 2)

function slice(values: List[Int]) -> List[Int]:
    return values[::-1]

function get(values: List[Int], i: Int) -> Option[Int]:
    return values.get(i)

function slice_try(values: List[Int]) -> Result[List[Int], SequenceError]:
    return values.try_slice(0, 10)

function fail_rhs() -> Int:
    assert false
    return 0

function before_rhs(values: List[Int], i: Int) -> List[Int]:
    var result = values
    result[idx(i)] += fail_rhs()
    return result

function nested(values: List[List[Int]]) -> List[List[Int]]:
    var result = values
    result[1][0] = 99
    return result

function concat(values: List[Int]) -> List[Int]:
    return values + values
)LANG");
    auto type=Type::list(Type::big_integer());
    auto input=Value::list(type,{integer("10"),integer("20")});
    ExecutionMetrics metrics;
    auto changed=interpret(m,"main",{input,integer("1"),integer("2")},{},&metrics);
    check(changed.str()=="[10, 22, 100]" && input.str()=="[10, 20]" && metrics.peak_list_bytes>0,"List value semantics and charge");
    check(interpret(m,"empty").str()=="[]","contextual empty List");
    check(interpret(m,"fixed",{Value::integer(Type::natural(8),llvm::APInt(8,2))}).str()=="[1, 2, 3]","contextual List literals");
    check(interpret(m,"explicit_type").str()=="[1, 2]","explicit List constructor");
    check(interpret(m,"slice",{input}).str()=="[20, 10]","List reverse slice");
    check(interpret(m,"get",{input,integer("1")}).bits.getZExtValue()==1,"List get present");
    check(interpret(m,"get",{input,integer("2")}).bits.isZero(),"List get absent");
    check(interpret(m,"slice_try",{input}).bits.getZExtValue()==1,"List try_slice error");
    auto nested=Value::list(Type::list(type),{input,input});
    check(interpret(m,"nested",{nested}).str()=="[[10, 20], [99, 20]]" && nested.str()=="[[10, 20], [10, 20]]","nested List replacement");
    check(interpret(m,"concat",{input}).str()=="[10, 20, 10, 20]","List concat");
    for (auto i:{"-1","2","1844674407370955161600000"})
        rejects("E_INDEX",[&]{interpret(m,"before_rhs",{input,integer(i)});});
    rejects("E_ASSERT",[&]{interpret(m,"before_rhs",{input,integer("0")});});
    std::size_t calls=0,checks_index=0,uses_index=0;
    std::optional<Reg> checked_index;
    for (const auto& block:m.function("main").blocks) for (const auto& inst:block.instructions) {
        if (inst.op==Op::Call && inst.callee=="idx") ++calls;
        if (inst.op==Op::CheckIndex) {++checks_index;checked_index=inst.result.id;}
        if ((inst.op==Op::Index || inst.op==Op::ReplaceIndex) && checked_index && inst.operands[1]==*checked_index) ++uses_index;
    }
    check(calls==1 && checks_index==1 && uses_index==2,"index call emitted once and checked index reused for read and write");
    ExecutionLimits limits;limits.list_elements=2;
    rejects("E_LIMIT",[&]{interpret(m,"concat",{input},limits);});
    limits={};limits.list_work_bytes=0;
    rejects("E_LIMIT",[&]{interpret(m,"concat",{input},limits);});
    limits={};limits.list_work_bytes=list_base_charge(type.sequence_element(),4);
    ExecutionMetrics failed_work;
    rejects("E_LIMIT",[&]{interpret(m,"concat",{input},limits,&failed_work);});
    check(failed_work.list_work_bytes==0,"mixed List work preflight is atomic");
    limits={};limits.list_live_bytes=input.resources().list;
    rejects("E_LIMIT",[&]{interpret(m,"concat",{input},limits);});
    check(run("function main() -> List[UInt[8]]:\n    return [1] + [2]\n").str()=="[1, 2]","contextual concat");
    check(run("function main() -> List[UInt[8]]:\n    val n: List[UInt[8]] = [2]\n    val x = [1] + n\n    return x\n").str()=="[1, 2]","neighbor typed list literal");
    check(run("function main() -> List[UInt[8]]:\n    val x = [1] + List::[UInt[8]](2)\n    return x\n").str()=="[1, 2]","explicit neighbor typed list literal");
    check(run("function main() -> Bool:\n    val x: List[UInt[8]] = [1]\n    return [1] == x and x == [1]\n")==Value::boolean(true),"symmetric typed List comparison");
    check(emit_object(m,"main").entry.list_runtime,"native List storage lowering enabled");
    check(run("function main() -> List[Result[Int, Bool]]:\n    val a: List[Result[Int, Bool]] = [Ok(1)]\n    val b: List[Result[Int, Bool]] = [Err(false)]\n    return a + b\n").items().size()==2,"concat transfers result obligations");
    for (auto [code,source]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_INFER","function f():\n    val x = []\n"},
        {"E_TYPE","function f():\n    val x = [1, true]\n"},
        {"E_MUTABILITY","function f():\n    val x = [1]\n    x.append(2)\n"},
        {"E_MUTABILITY","function f():\n    val x = [1]\n    x[0] = 2\n"},
        {"E_MUST_USE","function f(x: List[Result[Int, ConversionError]]):\n    var copy = x\n    copy[0] = Ok(1)\n    ignore copy\n"},
        {"E_ACCESS","function g(inout x: List[Int]) -> Int:\n    x.append(9)\n    return 1\nfunction f(values: List[Int]):\n    var x = values\n    x[0] = g(inout x)\n"},
    }) rejects(code,[&]{compile(source);});
}

void for_loops() {
    auto m=compile(R"LANG(
function source(values: List[Int]) -> List[Int]:
    return values

function main(values: List[Int]) -> (Int, List[Int]):
    var original = values
    var total = 0
    for value in source(original):
        if value == 2:
            original.append(9)
            continue
        total += value
        if value == 4:
            break
    return (total, original)

function shadow(value: List[Int]) -> (Int, List[Int]):
    var sum = 0
    for value in value:
        sum += value
    return (sum, value)

function nested(values: List[Int]) -> Int:
    var total = 0
    for x in values:
        for y in values:
            if y == 2:
                break
            total += x * y
        if x == 2:
            continue
        total += 100
    return total

function pairs(values: List[(Int, (Bool, UInt[8]))]) -> Int:
    var total = 0
    for (value, (accepted, _)) in values:
        if accepted:
            total += value
    return total

function generic[T](values: List[T], fallback: T) -> T:
    for value in values:
        return value
    return fallback

function array_sum(values: Array[Int, 3]) -> Int:
    var total = 0
    for value in values:
        total += value
    return total

function empty_array(values: Array[Int, 0]) -> Bool:
    for _ in values:
        return false
    return true

function text_count(text: Text) -> UInt[64]:
    var count: UInt[64] = 0
    for _ in text:
        count += 1
    return count

function text_scalars(text: Text) -> List[Char]:
    var result: List[Char] = []
    for scalar in text:
        result.append(scalar)
    return result

function bytes_sum(data: Bytes) -> UInt[64]:
    var total: UInt[64] = 0
    for byte in data:
        total += byte as UInt[64]
    return total

function handle_all(values: List[Result[Int, Bool]]) -> Int:
    var sum = 0
    for item in values:
        match item:
            case Ok(value):
                sum += value
            case Err(_):
                continue
    return sum

function explicit_ignore(values: List[Result[Int, Bool]]):
    for item in values:
        while true:
            break
        ignore item
        continue

function first_text(values: List[Text]) -> Text:
    return generic(values, "empty")
)LANG");
    auto ints=Type::list(Type::big_integer());
    auto input=Value::list(ints,{integer("1"),integer("2"),integer("3"),integer("4"),integer("5")});
    auto result=interpret(m,"main",{input});
    check(result.str()=="(8, [1, 2, 3, 4, 5, 9])" && input.str()=="[1, 2, 3, 4, 5]","for snapshot with mutation, continue and break");
    check(interpret(m,"shadow",{input}).str()=="(15, [1, 2, 3, 4, 5])","for source before binder shadowing");
    auto short_list=Value::list(ints,{integer("1"),integer("2"),integer("3")});
    check(interpret(m,"nested",{short_list}).str()=="206","nearest loop control");
    auto pair_type=m.function("pairs").parameters[0].type;
    auto p=[&](const char* value,bool accepted) {
        return Value::tuple({integer(value),Value::tuple({Value::boolean(accepted),Value::integer(Type::natural(8),llvm::APInt(8,9))})});
    };
    check(interpret(m,"pairs",{Value::list(pair_type,{p("5",true),p("10",false)})}).str()=="5","nested tuple binder and discard");
    check(interpret(m,"array_sum",{Value::array(Type::array(Type::big_integer(),3),{integer("1"),integer("2"),integer("3")})}).str()=="6","array for");
    check(interpret(m,"empty_array",{Value::array(Type::array(Type::big_integer(),0),{})})==Value::boolean(true),"empty array skips body");
    check(!emit_object(m,"empty_array").entry.bigint_runtime,"zero-extent iteration omits unreachable child runtime");
    check(interpret(m,"first_text",{Value::list(Type::list(Type::text()),{})}).data=="empty","generic empty fallback");
    auto text=Value::blob(Type::text(),"aé😀é");
    check(interpret(m,"text_scalars",{text}).items().size()==5,"Text iterates Unicode scalars, not graphemes");
    check(interpret(m,"text_scalars",{text}).items()[2]==Value::character(0x1f600),"supplementary scalar");
    check(interpret(m,"bytes_sum",{Value::blob(Type::bytes(),std::string("\0\xff",2))}).str()=="255","Bytes yields UInt8 including NUL and non-UTF8");
    check(interpret(m,"text_count",{Value::blob(Type::text(),"")}).str()=="0","empty Text");
    auto rt=Type::result(Type::big_integer(),Type::boolean());
    auto results=Value::list(Type::list(rt),{Value::variant(rt,0,{integer("9")}),Value::variant(rt,1,{Value::boolean(false)})});
    check(interpret(m,"handle_all",{results}).str()=="9","full traversal handles per-element Result");
    check(interpret(m,"explicit_ignore",{results})==Value::unit(),"nested break does not abandon outer Result tail");
    std::size_t calls=0,next=0,scalar_index=0;
    for (const auto& block:m.function("main").blocks) for (const auto& inst:block.instructions)
        if (inst.op==Op::Call && inst.callee=="source") ++calls;
    for (const auto& block:m.function("text_count").blocks) for (const auto& inst:block.instructions) {
        if (inst.op==Op::TextNext) ++next;
        if (inst.op==Op::Index || inst.op==Op::ScalarLength) ++scalar_index;
    }
    check(calls==1 && next==1 && !scalar_index,"single source call and byte cursor MIR");
    ExecutionMetrics moves;
    std::string long_text(10000,'a');
    auto count=interpret(m,"text_count",{Value::blob(Type::text(),long_text)},{},&moves);
    check(count.str()=="10000" && moves.interpreter_edge_copy_payload<=2*long_text.size(),"no repeated Text payload copying on CFG edges");

    for (auto [code,source]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_INTERFACE","function f():\n    for x in 1:\n        pass\n"},
        {"E_MUTABILITY","function f(xs: List[Int]):\n    for x in xs:\n        x = 1\n"},
        {"E_NAME","function f(xs: List[Int]) -> Int:\n    for x in xs:\n        pass\n    return x\n"},
        {"E_NAME","function f(xs: List[(Int, Int)]):\n    for (x, x) in xs:\n        pass\n"},
        {"E_TYPE","function f(xs: List[Int]):\n    for (x, y) in xs:\n        pass\n"},
        {"E_MUST_USE","function f(xs: List[Result[Int, Bool]]):\n    for item in xs:\n        pass\n"},
        {"E_MUST_USE","function f(xs: List[Result[Int, Bool]]):\n    for item in xs:\n        continue\n"},
        {"E_MUST_USE","function f(xs: List[Result[Int, Bool]]):\n    for item in xs:\n        ignore item\n        break\n"},
        {"E_MUST_USE","function f(xs: List[Result[Int, Bool]]) -> Result[Int, Bool]:\n    for item in xs:\n        return item\n    return Ok(0)\n"},
        {"E_MUST_USE","function f(xs: List[Result[Int, Bool]]) -> Result[Unit, Bool]:\n    for item in xs:\n        ignore item?\n    return Ok(())\n"},
        {"E_MUST_USE","function f(xs: List[Result[Int, Bool]]):\n    for _ in xs:\n        pass\n"},
        {"E_MUST_USE","function f(x: Result[Int, Bool]):\n    val _ = x\n"},
        {"E_MUST_USE","function f(x: (Int, Result[Int, Bool])):\n    val (first, _) = x\n"},
    }) rejects(code,[&]{compile(source);});
}

void iterator_protocol() {
    auto m=compile(R"LANG(struct Countdown:
    number: Int[32]
impl Iterator[Int[32]] for Countdown:
    function next(self: Self) -> Option[(Int[32], Self)]:
        if self.number <= 0:
            return None
        return Some((self.number, Countdown(self.number - 1)))
struct Source:
    number: Int[32]
impl Iterable[Countdown] for Source:
    function iter(self: Self) -> Countdown:
        return Countdown(self.number)
function consume[S: Iterable[C], C: Iterator[T], T](source: S, fallback: T) -> T:
    for value in source:
        return value
    return fallback
function main() -> Int[32]:
    return consume(Source(5), 0 as Int[32])
function narrow() -> List[Int[1]]:
    var values: List[Int[1]] = []
    for value in range(-1 as Int[1], 0 as Int[1]):
        values.append(value)
    return values
function named() -> List[Int]:
    var values: List[Int] = []
    for value in range(stop = 3, start = 1):
        values.append(value)
    return values
function stop_once(inout calls: Int) -> UInt[8]:
    calls += 1
    return 5
function compact() -> List[UInt[8]]:
    var values: List[UInt[8]] = []
    var calls = 0
    for i in range(stop_once(inout calls), step = 2):
        values.append(i)
    assert calls == 1
    val typed: Range[UInt[8], UInt[1]] = range(stop = 8)
    assert typed == range::[UInt[8]](8)
    assert range(5 as Int[8]) == range(0 as Int[8], 5 as Int[8])
    assert range(0 as Int[1]).next() == None
    assert range(-3).next() == None
    assert range(0).next() == None
    return values
function reverse() -> List[Int]:
    var values: List[Int] = []
    for i in range(step = -2, stop = -5):
        values.append(i)
    return values
function shadow(range: (Int) -> Int effects []) -> Int:
    return range(17)
function shadowed() -> Int:
    return shadow(n => n + 2)
function first_lazy() -> Int:
    for n in range(1000000000000000000000000000000000000):
        return n
    return -1
function zero():
    for n in range(0, 0, 0):
        pass
struct Generator:
    value: Int
extend Generator:
    function next(self: Self) -> Option[(Result[Int, Bool], Self)]:
        return Some((Ok(self.value), Generator(self.value + 1)))
function generated():
    for r in Generator(0):
        ignore r
        break
)LANG");
    check(interpret(m,"main").str()=="5","generic Iterable/Iterator constraints, inferred item and cursor");
    check(interpret(m,"narrow").str()=="[-1]","default range stride supports signed one-bit endpoints");
    check(interpret(m,"named").str()=="[1, 2]","range named endpoints/default stride");
    check(interpret(m,"compact").str()=="[0, 2, 4]","typed range evaluates stop once");
    check(interpret(m,"reverse").str()=="[0, -2, -4]","named step preserves direction");
    check(interpret(m,"shadowed").str()=="19","a local callable shadows range");
    for (auto call:{"range()", "range(start = 2)", "range(step = 2)", "range(start = 1, step = 2)"})
        rejects("E_ARGUMENT",[&]{compile(std::string("function f():\n    ignore ")+call+"\n");});
    for (auto call:{"range(true)", "range(2.0)", "range(4, step = false)"})
        rejects("E_TYPE",[&]{compile(std::string("function f():\n    ignore ")+call+"\n");});
    ExecutionLimits budget;budget.steps=500;
    check(interpret(m,"first_lazy",{},budget).str()=="0","range is lazy even with immense upper bound");
    rejects("E_ASSERT",[&]{interpret(m,"zero");});
    check(interpret(m,"generated")==Value::unit(),"future lazy Result values need not be handled");
    auto header=std::string(R"LANG(struct Cursor:
    pending: Result[Int, Bool]
extend Cursor:
    function next(self: Self) -> Option[(Int, Self)]:
        ignore self.pending
        return Some((1, Cursor(Ok(0))))
)LANG");
    rejects("E_MUST_USE",[&]{compile(header+"function f(c: Cursor):\n    for item in c:\n        break\n");});
    rejects("E_MUST_USE",[&]{compile(header+"function f(c: Cursor):\n    for item in c:\n        return\n");});
    rejects("E_TYPE",[&]{compile("function f(x: List[Range[Text, Int]]):\n    pass\n");});
    rejects("E_TYPE",[&]{compile("function f[T](x: Range[Text, T]):\n    pass\n");});
    rejects("E_TYPE",[&]{compile("function f():\n    val x = range(true, false)\n");});
    rejects("E_INTERFACE",[&]{compile(R"LANG(struct Bad:
    value: Int
extend Bad:
    function next(self: Self) -> Option[Int]:
        return None
function f(x: Bad):
    for item in x:
        pass
)LANG");});
    rejects("E_INTERFACE",[&]{compile(R"LANG(struct Bad:
    value: Int
extend Bad:
    function next(self: Self, extra: Int) -> Option[(Int, Self)]:
        return None
function f(x: Bad):
    for item in x:
        pass
)LANG");});
}

void access_modes() {
    auto m=compile(R"LANG(struct Pair:
    var a: Int[32]
    var b: Int[32]
    invariant a == b
impl Iterator[Int[32]] for Pair:
    function next(self: Self) -> Option[(Int[32], Self)]:
        return None
function both(inout a: Int[32], inout b: Int[32]):
    a += 1
    b += 1
function bump(inout x: Int[32]) -> Int[32]:
    x += 1
    return x
function pair() -> Pair:
    var x = Pair(10, 10)
    both(inout x.a, inout x.b)
    return x
function updates() -> (List[Int[32]], Int[32]):
    var xs: List[Int[32]] = [10, 20]
    var i: Int[32] = -1
    xs[bump(inout i)] += 3
    xs[0] += bump(inout xs[1])
    return (xs, i)
function set(inout place: Int[32], value: Int[32]):
    place = value
function order() -> (List[Int[32]], Int[32]):
    var xs: List[Int[32]] = [0, 0, 0]
    var i: Int[32] = 0
    set(value = bump(inout i), place = inout xs[bump(inout i)])
    return (xs, i)
function pipeline() -> (List[Int[32]], Int[32]):
    var xs: List[Int[32]] = [0, 0, 0]
    var i: Int[32] = 0
    xs[bump(inout i)] |> set(value = bump(inout i), place = inout it)
    return (xs, i)
struct Buffer:
    var values: List[Int[32]]
extend Buffer:
    function append(inout self: Self, value: Int[32]):
        self.values.append(value)
    function size(borrow self: Self) -> UInt[64]:
        return self.values.length()
function methods() -> (List[Int[32]], UInt[64]):
    var b = Buffer([1])
    b.append(2)
    b.values.append(3)
    return (b.values, b.size())
function failing(inout x: Int[32]) -> Result[Unit, Bool]:
    x += 1
    return Err(true)
function forward(inout x: Int[32]) -> Result[Unit, Bool]:
    failing(inout x)?
    return Ok(())
function err_commit() -> (Result[Unit, Bool], Int[32]):
    var x: Int[32] = 5
    val result = forward(inout x)
    return (result, x)
function fail_value() -> Result[Int[32], Bool]:
    return Err(false)
function skipped(inout x: Int[32]) -> Result[Unit, Bool]:
    set(inout x, fail_value()?)
    return Ok(())
function arg_early() -> (Result[Unit, Bool], Int[32]):
    var x: Int[32] = 9
    val r = skipped(inout x)
    return (r, x)
function checked(inout x: Int[32]) -> Int[32]:
    requires x >= 0
    ensures x == result
    x += 1
    return x
function checked_call() -> Int[32]:
    var x: Int[32] = 4
    val r = checked(inout x)
    return x + r
function borrow_result(borrow x: Result[Int, Bool]) -> Bool:
    match x:
        case Ok(_):
            return true
        case Err(_):
            return false
function keep_result(x: Result[Int, Bool]) -> Bool:
    val b = borrow_result(x)
    ignore x
    return b
function preserve(inout x: Result[Int, Bool]):
    pass
function result_place(x: Result[Int, Bool]) -> Result[Int, Bool]:
    var r = x
    preserve(inout r)
    return r
)LANG");
    check(interpret(m,"pair").str()=="Pair(a = 11, b = 11)","simultaneous writeback validates whole invariant");
    check(interpret(m,"updates").str()=="([34, 21], 0)","index exactly once and disjoint sibling RHS preserved");
    check(interpret(m,"order").str()=="([0, 0, 1], 2)","named args evaluate in source order");
    check(interpret(m,"pipeline").str()=="([0, 2, 0], 2)","pipe preserves logical place before later argument evaluation");
    check(interpret(m,"methods").str()=="([1, 2, 3], 3)","inout self uses mutable receiver and nested append");
    check(interpret(m,"err_commit").str()=="(Result[Unit, Bool].Err(error = true), 6)","normal Err propagates after inout writeback");
    check(interpret(m,"arg_early").str()=="(Result[Unit, Bool].Err(error = false), 9)","later argument ? abandons reservation without invocation");
    check(interpret(m,"checked_call").str()=="10","ensures sees final inout state and declared result");
    auto rt=Type::result(Type::big_integer(),Type::boolean());
    auto result=Value::variant(rt,0,{integer("42")});
    check(interpret(m,"keep_result",{result})==Value::boolean(true),"borrow observes Result without consuming caller obligation");
    check(interpret(m,"result_place",{result})==result,"inout transfers Result obligation back");
    check(run(R"LANG(struct Cell:
    var n: Int
    var r: Result[Int, Bool]
function bump(inout x: Int):
    x += 1
function main() -> Int:
    var values = [Cell(2, Ok(3))]
    bump(inout values[0].n)
    val n = values[0].n
    ignore values
    return n
)LANG").str()=="3","Result-free indexed subplace preserves aggregate obligation");
    check(run(R"LANG(function inspect(borrow x: Result[Int, Bool]) -> Bool:
    match x:
        case Ok(_):
            return true
        case Err(_):
            return false
function main() -> Bool:
    val values: List[Result[Int, Bool]] = [Ok(3)]
    val observed = inspect(values[0])
    ignore values
    return observed
)LANG")==Value::boolean(true),"borrow Result-bearing indexed storage without discharging whole list");
    check(run(R"LANG(interface Readable[T]:
    function read(borrow self: Self) -> T
struct Box[T]:
    var value: T
impl[T] Readable[T] for Box[T]:
    function read(borrow self: Self) -> T:
        return self.value
extend[T] Box[T]:
    function replace(inout self: Self, next: T):
        self.value = next
function replace[T](inout value: T, next: T):
    value = next
function read[S: Readable[T], T](borrow data: S) -> T:
    return data.read()
function main() -> (Int, Int):
    var box = Box(2)
    box.replace(9)
    replace(inout box.value, 10)
    return (read(box), box.value)
)LANG").str()=="(10, 10)","generic inout and borrow modes survive specialization and interface resolution");
    rejects("E_INTERFACE",[&]{compile(R"LANG(interface Readable:
    function read(borrow self: Self) -> Int
struct Box:
    value: Int
impl Readable for Box:
    function read(self: Self) -> Int:
        return self.value
)LANG");});
    // All access checker failures are independent of backend.
    const auto pre=std::string(R"LANG(function bump(inout x: Int) -> Int:
    x += 1
    return x
function both(inout a: Int, inout b: Int):
    pass
function inspect(borrow a: Int, inout b: Int):
    pass
function resize(inout xs: List[Int]) -> Int:
    xs.append(9)
    return 3
)LANG");
    for (auto [code,body]:std::vector<std::pair<std::string_view,std::string_view>>{
        {"E_ACCESS","    var x = 0\n    bump(x)\n"},
        {"E_MUTABILITY","    val x = 0\n    bump(inout x)\n"},
        {"E_ACCESS","    bump(inout 1)\n"},
        {"E_ACCESS","    var x = 0\n    both(inout x, inout x)\n"},
        {"E_ACCESS","    var x = 0\n    inspect(x, inout x)\n"},
        {"E_ACCESS","    var xs = [1]\n    xs[0] = resize(inout xs)\n"},
        {"E_ACCESS","    var xs = [1, 2]\n    var i = 0\n    both(inout xs[i], inout xs[1])\n"},
        {"E_ACCESS","    var xs = [1]\n    xs[resize(inout xs)] = 3\n"},
        {"E_ACCESS","    var x = 1\n    bump(borrow x)\n"},
    }) rejects(code,[&]{compile(pre+"function f():\n"+std::string(body));});
    rejects("E_MUTABILITY",[&]{compile("function f(borrow x: Int):\n    x = 0\n");});
    rejects("E_CONTRACT",[&]{compile(pre+"function f(inout x: Int):\n    requires bump(inout x) > 0\n    pass\n");});
    rejects("E_MUST_USE",[&]{compile("function read(borrow x: Result[Int, Bool]):\n    pass\nfunction f(x: Result[Int, Bool]):\n    read(x)\n");});
    rejects("E_MUST_USE",[&]{compile("function pass_back(inout x: Result[Int, Bool]):\n    pass\nfunction f(x: Result[Int, Bool]):\n    var y = x\n    pass_back(inout y)\n");});
}

void deferred_cleanup() {
    auto m=compile(R"LANG(function lifo() -> Int:
    var trace = 1
    do:
        defer:
            trace = trace * 10 + 1
        defer:
            trace = trace * 10 + 2
        trace = 3
    return trace
function snapshots(inout x: Int) -> Int:
    ensures x == result + 10
    defer:
        x += 10
    return x
function failing() -> Result[Int, Bool]:
    return Err(true)
function accept(inout value: Int, delta: Int):
    value += delta
function early(inout state: Int) -> Result[Unit, Bool]:
    defer:
        state += 10
    accept(inout state, failing()?)
    defer:
        state += 100
    return Ok(())
function loops() -> List[Int]:
    var values: List[Int] = []
    for i in range(0, 5):
        defer:
            values.append(i)
        if i == 2:
            continue
        if i == 3:
            break
        values.append(i + 10)
    return values
function while_cleanup() -> Int:
    var i = 0
    var total = 0
    while i < 3:
        defer:
            total += i
        i += 1
        if i == 2:
            continue
        if i == 3:
            break
    return total
function nested() -> Int:
    var trace = 0
    do:
        defer:
            defer:
                trace += 10
            for i in range(0, 3):
                defer:
                    trace += 1
                if i == 1:
                    break
    return trace
function shadow() -> (Int, Int):
    var x = 1
    var trace = 0
    do:
        defer:
            trace += x
        x += 2
        var x = 10
        defer:
            trace += x
        x += 10
    return (x, trace)
function result_cleanup(r: Result[Int, Bool]):
    defer:
        ignore r
function after_failure(r: Result[Int, Bool]) -> Result[Unit, Bool]:
    defer:
        ignore r
    ignore failing()?
    return Ok(())
function obligations() -> Int:
    var r: Result[Int, Bool] = Err(true)
    ignore r
    do:
        defer:
            ignore r
        defer:
            r = Ok(3)
    return 1
function item_cleanup(values: List[Result[Int, Bool]]):
    for item in values:
        defer:
            ignore item
        continue
function match_cleanup(flag: Bool) -> (Int, Int):
    var state = 1
    val selected = match flag:
        case true:
            defer:
                state += 10
            state
        case false:
            state
    return (selected, state)
function early_match(inout state: Int, flag: Bool) -> Int:
    return match flag:
        case true:
            defer:
                state += 10
            state
        case false:
            state
function stop(flag: Bool, inout trace: Int):
    if flag:
        defer:
            trace += 1
        return
    defer:
        trace += 2
)LANG");
    check(interpret(m,"lifo").str()=="321","defer LIFO reads late lexical values");
    auto nested_returns=compile(R"LANG(function choose(n: Int) -> Int:
    if n > 0:
        defer:
            assert n != 42
        if n == 1:
            return 10
        if n == 2:
            return 20
        return 30
    return 40
)LANG");
    std::size_t assertions=0;
    for (const auto& block:nested_returns.function("choose").blocks)
        for (const auto& op:block.instructions) assertions+=op.op==Op::Assert;
    check(assertions==1,"nested return edges share a single deferred assertion");
    auto loop_edges=compile(R"LANG(function walk(n: Int):
    var i = 0
    while i < 2:
        i += 1
        defer:
            assert n != 42
        if n == 1:
            break
        if n == 2:
            continue
        if n == 3:
            break
        continue
)LANG");
    assertions=0;
    for (const auto& block:loop_edges.function("walk").blocks)
        for (const auto& op:block.instructions) assertions+=op.op==Op::Assert;
    check(assertions==2,"loop cleanup has one deferred assertion per destination");
    hir::Limits tiny;tiny.cleanup_expansion=0;
    rejects("E_LIMIT",[&]{hir::compile(frontend::parse("function f():\n    defer:\n        pass\n","defer-limit.lsyn"),tiny);});
    check(interpret(hir::compile(frontend::parse("function f() -> Bool:\n    return true\n","ordinary.lsyn"),tiny),"f")==Value::boolean(true),
          "zero cleanup expansion budget does not penalize ordinary code");
    check(interpret(m,"snapshots",{integer("5")}).str()=="(5, 15)","return value snapshot, final inout and postcondition after cleanup");
    auto early=interpret(m,"early",{integer("2")});
    check(early.elements[0].bits.getZExtValue()==1 && early.elements[1].str()=="12","Err during argument preparation runs only reached cleanup");
    check(interpret(m,"loops").str()=="[10, 0, 11, 1, 2, 3]","for cleanup on ordinary/continue/break exits");
    check(interpret(m,"while_cleanup").str()=="6","while per-iteration cleanup");
    check(interpret(m,"nested").str()=="12","nested defer and loop-local break");
    check(interpret(m,"shadow").str()=="(3, 23)","defer retains resolved binding identity across shadowing");
    auto rt=Type::result(Type::big_integer(),Type::boolean());
    auto error=Value::variant(rt,1,{Value::boolean(true)});
    check(interpret(m,"result_cleanup",{error})==Value::unit(),"defer discharges obligation on normal fallthrough");
    check(interpret(m,"after_failure",{error}).bits.getZExtValue()==1,"defer discharges obligation on Err edge");
    check(interpret(m,"obligations").str()=="1","LIFO cleanup state sees obligation created by previous action");
    check(interpret(m,"item_cleanup",{Value::list(Type::list(rt),{error,error})})==Value::unit(),"per-item obligation handled by defer on continue");
    check(interpret(m,"match_cleanup",{Value::boolean(true)}).str()=="(1, 11)" &&
        interpret(m,"match_cleanup",{Value::boolean(false)}).str()=="(1, 1)","match tail evaluated before arm cleanup");
    check(interpret(m,"early_match",{integer("2"),Value::boolean(true)}).str()=="(2, 12)","return match crosses arm cleanup");
    check(interpret(m,"stop",{Value::boolean(true),integer("0")}).str()=="((), 1)" &&
        interpret(m,"stop",{Value::boolean(false),integer("0")}).str()=="((), 2)","branch registrations isolated");
    for (auto source:std::vector<std::string_view>{
        "function f():\n    defer:\n        return\n",
        "function g() -> Result[Unit, Bool]:\n    return Ok(())\nfunction f() -> Result[Unit, Bool]:\n    defer:\n        g()?\n    return Ok(())\n",
        "function f():\n    while true:\n        defer:\n            break\n        break\n",
        "function f():\n    for i in range(0, 2):\n        defer:\n            continue\n",
        "function f() -> Int:\n    defer:\n        return match true:\n            case true:\n                1\n            case false:\n                2\n    return 0\n"
    }) rejects("E_CONTROL",[&]{compile(source);});
    rejects("E_NAME",[&]{compile("function f():\n    defer:\n        ignore later\n    val later = 1\n");});
    rejects("E_MUST_USE",[&]{compile(R"LANG(function fail() -> Result[Unit, Bool]:
    return Err(true)
function f(r: Result[Int, Bool]) -> Result[Unit, Bool]:
    fail()?
    defer:
        ignore r
    return Ok(())
)LANG");});
    rejects("E_MUST_USE",[&]{compile(R"LANG(function fail() -> Result[Unit, Bool]:
    return Err(true)
function f(flag: Bool, r: Result[Int, Bool]) -> Result[Unit, Bool]:
    if flag:
        defer:
            ignore r
    fail()?
    return Ok(())
)LANG");});
    rejects("E_MUST_USE",[&]{compile("function f(values: List[Result[Int, Bool]]):\n    for item in values:\n        defer:\n            ignore item\n        break\n");});
    rejects("E_MUST_USE",[&]{compile(R"LANG(function f():
    var r: Result[Int, Bool] = Err(true)
    ignore r
    defer:
        r = Ok(1)
)LANG");});
}

void consuming_arguments() {
    auto values=compile(R"LANG(function one(value: Text) -> UInt[64]:
    return value.byte_length()
function two(left: Text, right: Text) -> Bool:
    return left == right
function direct(value: Text) -> UInt[64]:
    return one(value)
function borrowed(borrow value: Text) -> UInt[64]:
    return one(value)
function repeated(value: Text) -> Bool:
    return two(value, value)
function later(value: Text) -> Text:
    ignore one(value)
    return value
function named(value: Text) -> Text:
    ignore two(right = "xyz", left = value)
    return value
)LANG");
    auto moves=[&](const char* name) {
        for (const auto& block:values.function(name).blocks)
            for (const auto& inst:block.instructions) if (inst.op==Op::Call) return inst.transferred;
        throw std::runtime_error("expected a direct call");
    };
    check(moves("direct")==std::vector<std::uint32_t>{0},"terminal value parameter transfers");
    check(moves("borrowed").empty() && moves("repeated").empty() && moves("later").empty(),
          "loans, duplicate arguments and later uses prevent value transfer");
    check(moves("named")==std::vector<std::uint32_t>{1},"named argument moves by parameter position");
    auto m=compile(R"LANG(function consume(take value: Text) -> UInt[64]:
    return value.byte_length()
function identity[T](take value: T) -> T:
    return value
function count() -> UInt[64]:
    val text = "hello"
    return consume(take text)
function reinit() -> Text:
    var text = "a"
    text = identity(take text) + "b"
    return text
function alias() -> (UInt[64], Text):
    val text = "hello"
    val saved = text
    val n = consume(take text)
    return (n, saved)
function branch(flag: Bool) -> Text:
    var text = "old"
    if flag:
        ignore consume(take text)
    text = "after"
    return text
function loop() -> UInt[64]:
    var text = "hello"
    var result: UInt[64] = 0
    for i in range(0, 3):
        result += consume(take text)
        text = "new"
    return result
function while_loop(flag: Bool) -> Text:
    var text = "old"
    var again = flag
    while again:
        val n = consume(take text)
        text = "reinitialized"
        again = false
        continue
    return text
function gate(take value: Text) -> Bool:
    return value.byte_length() > 0
function conditional(flag: Bool) -> Text:
    var text = "old"
    val consumed = flag and gate(take text)
    text = "new"
    return text
function pipeline() -> UInt[64]:
    val text = "hello"
    return text |> take consume
struct Box[T]:
    value: T
extend[T] Box[T]:
    function unpack(take self: Self) -> T:
        return self.value
function method() -> Text:
    val boxed = Box("hello")
    return Box.unpack(take boxed)
function method_explicit() -> Text:
    val boxed = Box("hello")
    return Box::[Text].unpack(take boxed)
function method_pipe() -> Text:
    val boxed = Box("hello")
    return boxed |> take Box.unpack
function deferred(flag: Bool) -> Text:
    var text = "a"
    do:
        defer:
            text = "b"
        if flag:
            ignore consume(take text)
    return text
function guard(flag: Bool) -> Text:
    var text = "x"
    match flag:
        case true if gate(take text):
            text = "yes"
        case _:
            text = "no"
    return text
function exit_cleanup(inout status: Text) -> Result[Unit, Bool]:
    var text = "move"
    defer:
        text = "after"
    defer:
        status = "done"
    consume(take text)
    return Err(true)
function result_transfer(take value: Result[Int, Bool]) -> Result[Int, Bool]:
    return value
function result_owner(value: Result[Int, Bool]) -> Result[Int, Bool]:
    return result_transfer(take value)
)LANG");
    check(interpret(m,"count").str()=="5","explicit take of immutable binding");
    check(interpret(m,"reinit").data=="ab","whole-root assignment may reinitialize own moved value");
    check(interpret(m,"alias").str()=="(5, \"hello\")","ordinary copy survives consuming original binding");
    for (bool flag:{false,true}) {
        check(interpret(m,"branch",{Value::boolean(flag)}).data=="after","branch merge reinit");
        check(interpret(m,"conditional",{Value::boolean(flag)}).data=="new","short-circuit merge reinit");
        check(interpret(m,"deferred",{Value::boolean(flag)}).data=="b","defer reinitializes moved root before scope exit");
    }
    check(interpret(m,"loop").str()=="11","backedge reinitializes root");
    check(interpret(m,"while_loop",{Value::boolean(true)}).data=="reinitialized","while continue after reinit");
    check(interpret(m,"pipeline").str()=="5","pipe moves original binding");
    check(run(R"LANG(function eat(take x: Int) -> Bool:
    return x > 0
function main() -> Int:
    var x = 9
    if false:
        ignore eat(take x)
    val skipped = false and eat(take x)
    while false:
        ignore eat(take x)
    return x
)LANG").str()=="9","proven dead Boolean paths do not move bindings");
    for (auto entry:{"method","method_explicit","method_pipe"})
        check(interpret(m,entry).data=="hello","qualified consuming receiver with generic owner");
    check(interpret(m,"guard",{Value::boolean(false)}).data=="no" &&
        interpret(m,"guard",{Value::boolean(true)}).data=="yes","guard move flow and reinit");
    auto out=interpret(m,"exit_cleanup",{Value::blob(Type::text(),"before")});
    check(out.elements[1].data=="done","normal Err exit executes cleanup after move");
    auto rt=Type::result(Type::big_integer(),Type::boolean());
    auto r=Value::variant(rt,1,{Value::boolean(true)});
    check(interpret(m,"result_owner",{r})==r,"take transfers Result obligation");
    std::size_t count=0,alias=0;
    bool packed=false;
    for (const auto& block:m.function("count").blocks) for (const auto& i:block.instructions)
        if (i.op==Op::Call) count+=i.transferred.size();
    for (const auto& block:m.function("alias").blocks) for (const auto& i:block.instructions) {
        if (i.op==Op::Call) alias+=i.transferred.size();
        if (i.op==Op::Tuple && i.transferred==std::vector<std::uint32_t>{1}) packed=true;
    }
    check(packed,"the saved alias moves into the return tuple after the call");
    check(count==1 && alias==0,"MIR distinguishes exclusive dead register from live copied alias");
    check(run(R"LANG(distinct type Label = Int
function consume(take x: Label):
    pass
function main() -> Int:
    val label = Label(3)
    consume(take (label as Label))
    return label as Int
)LANG").str()=="3","identity cast produces a temporary, not a consuming place");

    const auto header=std::string(R"LANG(function consume(take x: Int) -> Int:
    return x
function inspect(borrow x: Int) -> Int:
    return x
function change(inout x: Int):
    x += 1
function first(take x: Int, y: Int) -> Int:
    return x
function mixed(borrow x: Int, take y: Int):
    pass
function fail_value() -> Result[Int, Bool]:
    return Err(true)
function gate(take x: Int) -> Bool:
    return x > 0
)LANG");
    for (auto body:std::vector<std::string_view>{
        "    var x = 1\n    ignore consume(take x)\n    ignore x\n",
        "    val x = 1\n    ignore consume(take x)\n    ignore consume(take x)\n",
        "    var x = 1\n    ignore consume(take x)\n    ignore inspect(x)\n",
        "    var x = 1\n    ignore consume(take x)\n    change(inout x)\n",
        "    var x = 1\n    ignore consume(take x)\n    x += 1\n",
        "    var x = 1\n    ignore consume(take x)\n    x = x + 1\n",
        "    var x = 1\n    if true:\n        ignore consume(take x)\n    ignore x\n",
        "    var x = 1\n    while true:\n        ignore consume(take x)\n",
        "    var x = 1\n    for i in range(0, 2):\n        ignore consume(take x)\n",
        "    var x = 1\n    ignore first(take x, x)\n",
        "    var x = 1\n    defer:\n        ignore x\n    ignore consume(take x)\n",
        "    var x = 1\n    ignore (x |> take consume)\n    ignore x\n",
        "    var x = 1\n    val checked = true and gate(take x)\n    ignore x\n",
        "    var x = 1\n    match true:\n        case true if gate(take x):\n            pass\n        case _:\n            ignore x\n",
        "    var values = [1, 2]\n    ignore consume(take values[0])\n",
        "    val x = 1\n    ignore consume(take x)\n    match 1:\n        case =x:\n            pass\n        case _:\n            pass\n",
        "    var x = 1\n    match 1:\n        case _ if gate(take x):\n            pass\n        case =x:\n            pass\n        case _:\n            pass\n",
    }) rejects("E_MOVE",[&]{compile(header+"function f():\n"+std::string(body));});
    rejects("E_MOVE",[&]{compile(header+"function f(borrow x: Int):\n    ignore consume(take x)\n");});
    rejects("E_MOVE",[&]{compile(header+"function f(inout x: Int):\n    ignore consume(take x)\n");});
    rejects("E_ACCESS",[&]{compile(header+"function f():\n    var x = 1\n    mixed(x, take x)\n");});
    rejects("E_ACCESS",[&]{compile(header+"function f():\n    val x=1\n    ignore consume(x)\n");});
    rejects("E_ACCESS",[&]{compile(header+"function f():\n    val x=1\n    ignore inspect(take x)\n");});
    rejects("E_CONTRACT",[&]{compile(header+"function f(x: Int):\n    requires consume(take x) > 0\n    pass\n");});
    rejects("E_MOVE",[&]{compile(header+"function f(take x: Int) -> Int:\n    ensures x > 0\n    return consume(take x)\n");});
    rejects("E_MOVE",[&]{compile(header+R"LANG(function f() -> Result[Unit, Bool]:
    var x = 1
    defer:
        ignore x
    ignore first(take x, fail_value()?)
    return Ok(())
)LANG");});
    rejects("E_MUST_USE",[&]{compile(R"LANG(function f(take x: Result[Int, Bool]):
    pass
)LANG");});
    rejects("E_ACCESS",[&]{compile(R"LANG(struct Box:
    value: Int
extend Box:
    function eat(take self: Self) -> Int:
        return self.value
function f():
    val b = Box(1)
    ignore b.eat()
)LANG");});
}

void shared_identity() {
    auto m=compile(R"LANG(function alias[T](share input: Shared[T]) -> Shared[T]:
    return input
function ordinary[T](value: T) -> T:
    return value
function consume(take input: Shared[Int]) -> Int:
    return input.get()
function main() -> (Bool, Bool, Bool, Bool, Int, UInt[8], Int):
    val a = Shared(3)
    val b = Shared(3)
    val copied = alias(share a)
    val piped = a |> share alias
    val values = [a, b]
    var snapshot = Shared([10, 20]).get()
    snapshot[0] = 99
    val x: Shared[UInt[8]] = Shared(1)
    val y = Shared::[UInt[8]](2)
    return (a != b, copied == a, piped == a, values == [ordinary(a), b], consume(take copied), x.get() + y.get(), snapshot[0])
function snapshot() -> Int:
    val original = Shared([1, 2])
    var values = original.get()
    values.append(3)
    return original.get()[1]
function internal(share x: Shared[Int]) -> Int:
    return x.get()
function external_result() -> Option[Shared[Int]]:
    return Some(Shared(9))
)LANG");
    check(interpret(m,"main").str()=="(true, true, true, true, 3, 3, 99)","Shared identity, copy, share, pipe and contextual values");
    check(interpret(m,"snapshot").str()=="2","Shared.get returns an independent value snapshot");
    rejects("E_ABI",[&]{interpret(m,"internal",{});});
    rejects("E_ABI",[&]{interpret(m,"external_result",{});});
    rejects("E_ABI",[&]{emit_llvm_ir(m,"external_result");});
    rejects("E_ABI",[&]{emit_llvm_ir(m,"internal");});
    rejects("E_TYPE",[]{compile("function f(share x: Int):\n    pass\n");});
    rejects("E_TYPE",[]{compile("function f(x: Shared[Result[Int, Bool]]):\n    pass\n");});
    rejects("E_ACCESS",[]{compile("function f(share x: Shared[Int]):\n    pass\nfunction g():\n    f(Shared(1))\n");});
    rejects("E_ACCESS",[]{compile("function f(x: Shared[Int]):\n    pass\nfunction g():\n    f(share Shared(1))\n");});
    rejects("E_TYPE",[]{compile("function f():\n    val x = Shared(1)\n    ignore x[0]\n");});
    rejects("E_UNSUPPORTED",[]{compile(R"LANG(extend Shared[Int]:
    function own(share self: Self) -> Shared[Int]:
        return self
)LANG");});
    check(run(R"LANG(type Handle = Shared[Int]
function keep(share x: Handle) -> Handle:
    return x
function main() -> Bool:
    val x = Shared(8)
    return keep(share x) == x
)LANG")==Value::boolean(true),"transparent alias retains shared ownership contract");
    auto value=Value::shared(Type::shared(Type::boolean()),Value::boolean(true));
    check(value==value && value!=Value::shared(value.type,Value::boolean(true)) && value.shared_value()==Value::boolean(true),"host identity is fresh");
    Function f{"literal",{},value.type,{{{},{{{0,value.type},Op::Constant,{},value,{},{}}},{ExitKind::Return,0,{},{}}}},{}};
    rejects("E_MIR",[&]{VerifiedModule::verify({{f}});});
}

void effects() {
    auto m=compile(R"LANG(function increment(inout x: Int):
    effects [mutate]
    x += 1
function local(x: Int) -> Int:
    effects []
    var result = x
    increment(inout result)
    return result
function read(borrow x: Shared[Int]) -> Int:
    effects []
    return x.get()
function fresh(x: Int) -> Shared[Int]:
    effects [identity]
    return Shared(x)
function relay(x: Int) -> Int:
    return fresh(x).get()
function envelope(x: Int) -> Int:
    effects [identity, io, suspend,]
    return x
function caller_of_envelope(x: Int) -> Int:
    return envelope(x)
function first(n: Int) -> Int:
    if n == 0:
        return 0
    return second(n - 1)
function second(n: Int) -> Int:
    if n == 0:
        return Shared(0).get()
    return first(n - 1)
function delayed() -> Int:
    defer:
        ignore Shared(1)
    return 3
function main() -> Int:
    requires local(1) == 2
    ensures result == 3
    return local(2)
)LANG");
    check(m.function("increment").inferred_effects==effect_mutate,"caller-visible mutation capability");
    check(m.function("local").inferred_effects==0 && m.function("read").published_effects()==0,"local mutation and reading existing identity have no outward effects");
    check(m.function("fresh").inferred_effects==effect_identity && m.function("relay").inferred_effects==effect_identity,"identity propagates transitively");
    check(m.function("envelope").inferred_effects==0 && m.function("envelope").published_effects()==(effect_identity|effect_io|effect_suspend),
        "declared bound is distinct from inferred body");
    check(m.function("caller_of_envelope").inferred_effects==(effect_identity|effect_io|effect_suspend),"callers rely on declared bound");
    check(m.function("first").inferred_effects==effect_identity && m.function("second").inferred_effects==effect_identity,
        "recursive fixed point");
    check(m.function("delayed").inferred_effects==effect_identity,"deferred effects included");
    check(interpret(m,"main").str()=="3","pure contract can call local mutation helper");
    check(interpret(m,"relay",{integer("8")}).str()=="8","verified effects do not change execution");
    for (auto source:std::vector<std::string_view>{
        "function f():\n    effects []\n    ignore Shared(1)\n",
        "function f(inout x: Int):\n    effects []\n    pass\n",
        "function f():\n    effects [identity, identity]\n    pass\n",
        "function f():\n    effects [mystery]\n    pass\n",
        "function f() -> Int:\n    effects []\n    return g()\nfunction g() -> Int:\n    return Shared(1).get()\n",
        "function f() -> Int:\n    effects []\n    return g()\nfunction g() -> Int:\n    effects [identity]\n    return 1\n",
        "function f() -> Int:\n    requires Shared(1).get() == 1\n    return 1\n",
        "function f() -> Int:\n    ensures result == g()\n    return 1\nfunction g() -> Int:\n    return Shared(1).get()\n",
        "function f() -> Int:\n    requires g() == 1\n    return 1\nfunction g() -> Int:\n    effects [io]\n    return 1\n",
        "function f(n: Int) -> Int:\n    effects []\n    if n == 0:\n        return 1\n    return g(n - 1)\nfunction g(n: Int) -> Int:\n    if n == 0:\n        return Shared(1).get()\n    return f(n - 1)\n",
        "function f():\n    effects []\n    defer:\n        ignore Shared(1)\n",
    }) rejects("E_EFFECT",[&]{compile(source);});
    const auto prefix=std::string(R"LANG(struct Box[T]:
    value: T
interface Read:
    function read(self: Self) -> Int:
        effects []
function accept[X: Read](value: X) -> Int:
    return 42
)LANG");
    const auto suffix=std::string(R"LANG(function main() -> Int:
    return accept(Box(7))
)LANG");
    auto structural=prefix+R"LANG(extend[T] Box[T]:
    function read(self: Self) -> Int:
        return 7
)LANG"+suffix;
    auto inferred=compile(structural);
    check(interpret(inferred,"main").str()=="42" && !inferred.get().effect_requirements.empty(),
        "structural bound forces a concrete method proof even if unused");
    rejects("E_EFFECT",[&]{compile(prefix+R"LANG(extend[T] Box[T]:
    function read(self: Self) -> Int:
        return Shared(7).get()
)LANG"+suffix);});
    rejects("E_INTERFACE",[&]{compile(prefix+R"LANG(extend[T] Box[T]:
    function read(self: Self) -> Int:
        effects [identity]
        return 7
)LANG"+suffix);});
    rejects("E_EFFECT",[&]{compile(prefix+R"LANG(impl Read for Int:
    function read(self: Self) -> Int:
        return Shared(7).get()
)LANG");});
    rejects("E_EFFECT",[&]{compile(prefix+R"LANG(impl[T] Read for Box[T]:
    function read(self: Self) -> Int:
        return Shared(7).get()
function main() -> Int:
    return Box(1).read()
)LANG");});
    const auto partial=std::string(R"LANG(struct Box[T]:
    value: T
interface Read:
    function one(self: Self) -> Int:
        effects []
    function two(self: Self) -> Int:
        effects []
impl[T] Read for Box[List[T]]:
    function one(self: Self) -> Int:
        return 1
extend[T] Box[T]:
    function two(self: Self) -> Int:
        return Shared(2).get()
)LANG");
    check(run(partial+"function main() -> Int:\n    return Box(1).two()\n").str()=="2","unrelated extend instance is not constrained by impl");
    rejects("E_EFFECT",[&]{compile(partial+"function main() -> Int:\n    return Box([1]).two()\n");});
    const auto constrained_partial=std::string(R"LANG(struct Box[T]:
    value: T
interface Allowed:
    function tag(self: Self) -> Int
extend Int:
    function tag(self: Self) -> Int:
        return self
interface Read:
    function one(self: Self) -> Int:
        effects []
    function two(self: Self) -> Int:
        effects []
impl[T: Allowed] Read for Box[T]:
    function one(self: Self) -> Int:
        return 1
extend[T] Box[T]:
    function two(self: Self) -> Int:
        return Shared(2).get()
)LANG");
    check(run(constrained_partial+"function main() -> Int:\n    return Box(true).two()\n").str()=="2",
        "definitely unmet generic constraint does not impose effect bound");
    rejects("E_EFFECT",[&]{compile(constrained_partial+"function main() -> Int:\n    return Box(1).two()\n");});
    auto narrower=compile(R"LANG(interface Bound:
    function read(self: Self) -> Int:
        effects [identity]
interface Pure:
    function read(self: Self) -> Int:
        effects []
interface Both extends Bound, Pure:
    function read(self: Self) -> Int
impl Both for Int:
    function read(self: Self) -> Int:
        return self
function use[T: Both](value: T) -> Int:
    return value.read()
function main() -> Int:
    effects []
    return use(7)
)LANG");
    check(interpret(narrower,"main").str()=="7","inherited effect bounds intersect");
    auto args=frontend::parse("function main():\n    pass\n","limit.lsyn");
    hir::Limits limited;limited.mir.effect_work=0;
    rejects("E_LIMIT",[&]{hir::compile(args,limited);});
    auto verified=m.get();
    verified.functions[0].inferred_effects=effect_all;
    check(VerifiedModule::verify(verified).function("increment").inferred_effects==effect_mutate,"raw declared inference is recomputed");
    verified.functions[0].effect_upper=255;
    rejects("E_MIR",[&]{VerifiedModule::verify(verified);});
}

void callback_fields() {
    // All fields have the same explicit upper bound. Only the selected
    // implementation can establish the lower bound used for replay.
    auto m=compile(R"LANG(type Handler = (Int) -> Int effects [identity, io]
distinct type Action = Handler
struct Pair:
    var left: Action
    var right: Action
function fresh(n: Int) -> Int:
    return Shared(n).get()
function write(n: Int) -> Int:
    ignore stdout.write_line("call")
    return n
function clean(n: Int) -> Int:
    return n
function changed(n: Int) -> Int:
    var pair = Pair(Action(fresh), Action(write))
    pair.left = Action(clean)
    val f = pair.left as Handler
    return f(n)
function sibling(n: Int) -> Int:
    var pair = Pair(Action(fresh), Action(write))
    pair.left = Action(clean)
    val f = pair.right as Handler
    return f(n)
function both(n: Int) -> Int:
    val pair = Pair(Action(fresh), Action(write))
    val f = pair.left as Handler
    val g = pair.right as Handler
    return f(n) + g(n)
function replaced(n: Int) -> Int:
    var pair = Pair(Action(clean), Action(clean))
    pair.left = Action(fresh)
    val f = pair.left as Handler
    return f(n)
)LANG");
    auto evidence=detail::grounded_effects(m.get(),2048);
    auto mask=[&](std::string_view name) {
        return evidence.at(&m.function(name)-m.get().functions.data());
    };
    check(mask("changed")==0 && mask("sibling")==effect_io && mask("replaced")==effect_identity,
        "distinct callbacks respect field replacement and preserve untouched siblings");
    check(mask("both")==(effect_identity|effect_io) &&
        m.function("changed").inferred_effects==(effect_identity|effect_io),
        "two paths through the same register preserve the declared bound");
    auto limited=detail::grounded_effects(m.get(),0);
    check(!limited.at(&m.function("both")-m.get().functions.data()),
        "exhausted replay budget does not justify a cached effect");

    auto variants=compile(R"LANG(type Handler = (Int) -> Int effects [identity, io]
distinct type Action = Handler
struct Pair:
    left: Action
    right: Action
enum Choice:
    Skip
    Single(f: Handler)
    Double(f: Handler, g: Handler)
function fresh(n: Int) -> Int:
    return Shared(n).get()
function write(n: Int) -> Int:
    ignore stdout.write_line("call")
    return n
function selected(n: Int) -> Int:
    val choice: Option[Choice] = Some(Choice.Double(write, fresh))
    match choice:
        case Some(c):
            match c:
                case Choice.Skip:
                    return n
                case Choice.Single(f):
                    return f(n)
                case Choice.Double(_, g):
                    return g(n)
        case None:
            return n
function failed(n: Int) -> Int:
    val r: Result[Handler, Handler] = Err(write)
    match r:
        case Ok(_):
            return n
        case Err(f):
            return f(n)
function created(n: Int) -> Int:
    match Action.try_create(write):
        case Ok(action):
            match Pair.try_create(Action(fresh), action):
                case Ok(pair):
                    val g = pair.right as Handler
                    return g(n)
                case Err(_):
                    return n
        case Err(_):
            return n
function read(n: Int) -> Int:
    val rows = Array((write, fresh), (write, fresh))
    match rows.get(n):
        case Some(pair):
            return pair[1](n)
        case None:
            return n
function joined(n: Int) -> Int:
    var item = Choice.Single(fresh)
    var i = n
    while i > 0:
        item = Choice.Double(fresh, write)
        i -= 1
    match item:
        case Choice.Skip:
            return n
        case Choice.Single(f):
            return f(n)
        case Choice.Double(_, g):
            return g(n)
)LANG");
    auto bounds=detail::grounded_effects(variants.get(),2048);
    auto lower=[&](std::string_view name) {
        return bounds.at(&variants.function(name)-variants.get().functions.data());
    };
    check(lower("selected")==effect_identity,"nested Some selects the active variant and field");
    check(lower("joined")==(effect_identity|effect_io),"loop carries both active variant paths");
    check(lower("failed")==effect_io,"Err carries its own callback");
    check(lower("created")==effect_io,"try_create follows Ok through product and distinct wrappers");
    check(lower("read")==effect_identity,"get preserves the projected path under Some");

    auto returned=compile(R"LANG(type Handler = (Int) -> Int effects [identity, io]
function fresh(n: Int) -> Int:
    return Shared(n).get()
function write(n: Int) -> Int:
    ignore stdout.write_line("call")
    return n
function factory() -> Handler:
    return fresh
function unused() -> Int:
    val f = factory()
    ignore f
    return 0
function invoked(n: Int) -> Int:
    val f = factory()
    return f(n)
function exchange(x: Handler, y: Handler) -> (Handler, Handler):
    return (y, x)
function relay[T](x: T, n: Int) -> T:
    if n > 0:
        return relay(x, n - 1)
    return x
function selected(n: Int) -> Int:
    val a = exchange(write, fresh)
    val b = exchange(fresh, write)
    val left = relay(a, n)
    val right = relay(b, n)
    return left[0](n) + right[1](n)
function choose(x: Handler, y: Handler, n: Int) -> Handler:
    if n > 0:
        return choose(y, x, n - 1)
    return x
function either(n: Int) -> Int:
    val f = choose(fresh, write, n)
    return f(n)
function twice(n: Int) -> Int:
    val a = relay(exchange(fresh, write), n)
    val b = relay(exchange(write, fresh), n)
    return a[0](n) + b[0](n)
)LANG");
    auto origins=detail::grounded_effects(returned.get(),2048);
    auto actual=[&](std::string_view name) {
        return origins.at(&returned.function(name)-returned.get().functions.data());
    };
    check(!actual("factory") && !actual("unused") && actual("invoked")==effect_identity,
        "returning or dropping a handler does not invoke it");
    check(actual("selected")==effect_identity && returned.function("selected").inferred_effects==(effect_identity|effect_io),
        "return path binds arguments at each call and preserves explicit permissions");
    check(actual("either")==(effect_identity|effect_io),"recursive factory swaps argument positions");
    check(actual("twice")==(effect_identity|effect_io),"new callers receive previously discovered parameter paths");

    std::string selectors=R"LANG(type Handler = (Int) -> Int effects [identity, io]
type Selector = (Handler, Handler) -> Handler effects []
function fresh(n: Int) -> Int:
    return Shared(n).get()
function write(n: Int) -> Int:
    ignore stdout.write_line("call")
    return n
function left(x: Handler, y: Handler) -> Handler:
    return x
function right(x: Handler, y: Handler) -> Handler:
    return y
function apply(sel: Selector, x: Handler, y: Handler) -> Handler:
    return sel(x, y)
function selected(n: Int) -> Int:
    val f = apply(left, fresh, write)
    val g = apply(right, write, fresh)
    return f(n) + g(n)
function unknown(sel: Selector, n: Int) -> Int:
    val f = sel(fresh, write)
    return f(n)
function dynamic(n: Int) -> Int:
    val items = Array(left, right)
    val f = items[n](fresh, write)
    return f(n)
function factory() -> Selector:
    return right
function nested(n: Int) -> Int:
    val make = factory
    val sel = make()
    val f = sel(fresh, write)
    return f(n)
function recursive(sel: Selector, x: Handler, y: Handler, n: Int) -> Handler:
    if n > 0:
        return recursive(sel, y, x, n - 1)
    return sel(x, y)
function swapped(n: Int) -> Int:
    val f = recursive(left, fresh, write, n)
    return f(n)
function pick(x: Handler, y: Handler) -> (Handler, Handler):
    return (y, x)
function projected(n: Int) -> Int:
    val make = pick
    val items = make(fresh, write)
    return items[1](n)
function rebuild(sel: Selector, x: Handler, y: Handler, n: Int) -> Handler:
    if n > 0:
        return rebuild(right, x, y, n - 1)
    return sel(x, y)
function rebuilt(n: Int) -> Int:
    val f = rebuild(left, fresh, write, n)
    return f(n)
)LANG";
    std::string previous="initial";
    selectors+="function initial(sel: Selector, x: Handler, y: Handler, n: Int) -> Handler:\n    return sel(x, y)\n";
    for (int i=0;i<24;++i) {
        auto name="branch"+std::to_string(i);
        selectors+="function "+name+"(sel: Selector, x: Handler, y: Handler, n: Int) -> Handler:\n"
            "    if n > 0:\n        return "+previous+"(sel, x, y, n - 1)\n"
            "    return "+previous+"(sel, x, y, n)\n";
        previous=name;
    }
    selectors+="function deep(n: Int) -> Int:\n    val sel = left\n    val f = "+previous+
        "(sel, fresh, write, n)\n    return f(n)\n";
    auto indirect=compile(selectors);
    auto resolved=detail::grounded_effects(indirect.get(),4096);
    auto evidence_for=[&](std::string_view name) {
        return resolved.at(&indirect.function(name)-indirect.get().functions.data());
    };
    check(evidence_for("selected")==effect_identity,"selector remains paired with arguments from its own invocation");
    check(!evidence_for("unknown") && indirect.function("unknown").inferred_effects==(effect_identity|effect_io),
        "unknown selector supplies no evidence and still enforces the published bound");
    check(evidence_for("dynamic")==(effect_identity|effect_io),"array of selectors can return either argument");
    check(evidence_for("nested")==effect_io,"indirect factory returns a second factory");
    check(evidence_for("projected")==effect_identity,"retain tuple projection across an indirect call");
    check(evidence_for("deep")==effect_identity,"forwarded selector shares summaries across a branching chain");
    check(evidence_for("rebuilt")==(effect_identity|effect_io),"a rebuilt recursive selector stops at a repeated producer");
    check(evidence_for("swapped")==(effect_identity|effect_io),"recursive selector forwards swapped inputs");

    std::string source=R"LANG(struct Box[T]:
    value: T
function leaf(n: Int) -> Int:
    return Shared(n).get()
function other(n: Int) -> Int:
    ignore stdout.write_line("call")
    return n
)LANG";
    constexpr int count=24;
    for (int i=0;i<count;++i) {
        source+="function h"+std::to_string(i)+"(n: Int) -> Int:\n";
        if (!i) source+="    if n == 0:\n        return leaf(n)\n";
        source+="    val slots = Box((other, h"+std::to_string((i+1)%count)+"))\n"
                "    val rows = Array(slots, slots)\n"
                "    val f = rows[0].value[1]\n"
                "    return f(n - 1)\n";
    }
    hir::Limits budget;
    budget.mir.effect_work=2048;
    auto ring=hir::compile(frontend::parse(source,"fields.lsyn"),budget);
    for (int i=0;i<count;++i)
        check(ring.function("h"+std::to_string(i)).inferred_effects==effect_identity,
            "projected callback skips the unrelated io field");
}

void callback_parameters() {
    auto m=compile(R"LANG(type Handler = (Int) -> Int effects [identity, io]
type Runner = (Handler, Handler, Int) -> Int effects [identity, io]
function fresh(n: Int) -> Int:
    return Shared(n).get()
function write(n: Int) -> Int:
    ignore stdout.write_line("call")
    return n + 100
function left(f: Handler, g: Handler, n: Int) -> Int:
    return f(n)
function right(f: Handler, g: Handler, n: Int) -> Int:
    return g(n)
function route(run: Runner, f: Handler, g: Handler, n: Int) -> Int:
    return run(f, g, n)
function selected(n: Int) -> Int:
    return route(left, fresh, write, n) + route(right, write, fresh, n)
function ignored(f: Handler, n: Int) -> Int:
    return n
function unused(n: Int) -> Int:
    return ignored(write, n)
function invoke(f: Handler, n: Int) -> Int:
    return f(n)
function nested(n: Int) -> Int:
    val f = fresh
    val cb: Handler = x => invoke(f, x)
    return invoke(cb, n)
function recursive(f: Handler, g: Handler, n: Int) -> Int:
    if n > 0:
        return recursive(g, f, n - 1)
    return f(n)
function swapped(n: Int) -> Int:
    return recursive(write, fresh, n)
function split(f: Handler, g: Handler, n: Int) -> Handler:
    ignore f(n)
    return g
function only(n: Int) -> Int:
    ignore split(fresh, write, n)
    return n
function both(n: Int) -> Int:
    val f = split(fresh, write, n)
    return f(n)
)LANG");
    auto bounds=detail::grounded_effects(m.get(),4096);
    auto lower=[&](std::string_view name) {
        return bounds.at(&m.function(name)-m.get().functions.data());
    };
    check(!lower("unused") && !lower("invoke"),"unused and unknown callback arguments supply no evidence");
    check(lower("selected")==effect_identity && m.function("selected").inferred_effects==(effect_identity|effect_io),
        "each runner invokes its own chosen argument without narrowing the published contract");
    check(lower("nested")==effect_identity,"forward a captured callback through a named wrapper");
    check(lower("swapped")==(effect_identity|effect_io),"recursive wrapper invokes either argument");
    check(lower("only")==effect_identity && lower("both")==(effect_identity|effect_io),
        "invocation and result of a direct call have independent paths");

    // Every wrapper forwards the same argument. A separate walk from
    // each wrapper would exhaust the budget before reaching the caller.
    std::string source=R"LANG(type Handler = (Int) -> Int effects [identity]
function fresh(n: Int) -> Int:
    return Shared(n).get()
function link0(f: Handler, n: Int) -> Handler:
    ignore f(n)
    return f
)LANG";
    for (int i=1;i<=64;++i)
        source+="function link"+std::to_string(i)+"(f: Handler, n: Int) -> Handler:\n"
            "    return link"+std::to_string(i-1)+"(f, n)\n";
    source+="function deep(n: Int) -> Int:\n    ignore link64(fresh, n)\n    return n\n";
    auto chain=compile(source);
    auto limited=detail::grounded_effects(chain.get(),512);
    check(limited.at(&chain.function("deep")-chain.get().functions.data())==effect_identity,
        "forwarding chain uses one traversal within the replay budget");
}

void callback_captures() {
    auto m=compile(R"LANG(type Handler = (Int) -> Int effects [identity, io]
type Selector = (Handler, Handler) -> Handler effects []
type Thunk = () -> Handler effects []
type Maker = (Handler) -> Handler effects []
function fresh(n: Int) -> Int:
    return Shared(n).get()
function write(n: Int) -> Int:
    ignore stdout.write_line("call")
    return n + 100
function left(x: Handler, y: Handler) -> Handler:
    return x
function right(x: Handler, y: Handler) -> Handler:
    return y
function wrap(f: Handler) -> Handler:
    return n => f(n)
function pack(f: Handler) -> Thunk:
    return () => f
function choose(sel: Selector, f: Handler) -> Maker:
    return g => sel(f, g)
function unused(n: Int) -> Int:
    val f = wrap(write)
    ignore f
    return n
function used(n: Int) -> Int:
    val f = wrap(fresh)
    return f(n)
function returned(n: Int) -> Int:
    val make = pack(write)
    val f = make()
    return f(n)
function selected(n: Int) -> Int:
    val a = choose(left, fresh)
    val b = choose(right, write)
    val f = a(write)
    val g = b(fresh)
    return f(n) + g(n)
function nested(n: Int) -> Int:
    val f = wrap(pack(wrap(write))())
    return f(n)
function visible(f: Handler) -> (Handler, Int) -> Int effects [identity, io]:
    return (g, n) => f(g(n))
function both(n: Int) -> Int:
    val use = visible(write)
    return use(fresh, n)
function dropped(n: Int) -> Int:
    val make = pack(write)
    ignore make()
    return n
function loop(n: Int) -> Int:
    var f: Handler = fresh
    for i in range(0, n):
        val prev = f
        f = x => prev(x)
    return f(n)
)LANG");
    auto bounds=detail::grounded_effects(m.get(),4096);
    auto lower=[&](std::string_view name) {
        return bounds.at(&m.function(name)-m.get().functions.data());
    };
    check(!lower("unused") && !lower("dropped"),"capturing or returning a callback does not invoke it");
    check(lower("used")==effect_identity && lower("returned")==effect_io,"invoke a captured or returned callback");
    check(lower("selected")==effect_identity && m.function("selected").inferred_effects==(effect_identity|effect_io),
        "captured selector and visible argument retain their own scopes and published contract");
    check(lower("nested")==effect_io,"follow a captured callback through nested returned closures");
    check(lower("both")==(effect_identity|effect_io),"bind visible argument and capture at different sites");
    check(lower("loop")==effect_identity,"loop-carried closure resolves to its initial handler");

    // Reading the same array repeatedly should cost one traversal of
    // its entries, not one traversal per invocation.
    std::string source="function fresh(n: Int) -> Int:\n    return Shared(n).get()\n"
        "function many(n: Int) -> Int:\n    val handlers = Array(fresh";
    for (int i=1;i<64;++i) source+=", fresh";
    source+=")\n";
    for (int i=0;i<64;++i) source+="    ignore handlers[0](n)\n";
    source+="    return n\n";
    hir::Limits budget;
    budget.mir.effect_work=2048;
    auto many=hir::compile(frontend::parse(source,"many.lsyn"),budget);
    check(many.function("many").inferred_effects==effect_identity,"share terminal calls within the effect budget");
}

void callable_values() {
    auto m=compile(R"LANG(type Transformer = (Int[16]) -> Int[16] effects []
struct Operator:
    apply: Transformer
function plus(value: Int[16]) -> Int[16]:
    effects []
    return value + 1
function minus(value: Int[16]) -> Int[16]:
    effects []
    return value - 1
function inferred(value: Int[16]) -> Int[16]:
    return value
function pick(flag: Bool) -> Transformer:
    if flag:
        return plus
    return minus
function identity[T](value: T) -> T:
    effects []
    return value
function apply[T](callback: (T) -> T effects [], x: T) -> T:
    return callback(x)
function main(flag: Bool) -> (Int[16], Int[16], Int[16], Int[16], Int[16], UInt[8]):
    var callback = pick(flag)
    val first = callback(10)
    callback = minus
    val second = 10 |> callback
    val callbacks: List[Transformer] = [plus, inferred]
    val entry = Operator(apply = callbacks[0])
    val id: Transformer = identity
    val explicit = identity::[UInt[8]]
    return (first, second, pick(false)(5), entry.apply(3), apply(id, 7 as Int[16]), explicit(9))
function zero() -> Bool:
    effects []
    return true
function no_arguments() -> Bool:
    val callback = zero
    return callback()
function from_tuple() -> Int[16]:
    val tuple = (plus, minus)
    return tuple[1](5)
function external() -> Transformer:
    return plus
function take_text(take x: Text) -> Text:
    effects []
    return x
function borrow_list(borrow x: List[Int]) -> Int:
    effects []
    return x[0]
function share_int(share x: Shared[Int]) -> Int:
    effects []
    return x.get()
function add(inout x: Int):
    effects [mutate]
    x += 1
function subtract(inout x: Int):
    effects [mutate]
    x -= 1
function rebind(inout f: (inout Int) -> Unit effects [mutate]) -> Int:
    f = subtract
    return 0
function ownership() -> (Int, Int, Text, Int):
    var x = 5
    var callback = add
    callback(inout x)
    var values = [x]
    values[rebind(inout callback)] |> inout callback
    val move = take_text
    val text = "hello"
    val moved = move(take text)
    val shared = Shared(42)
    val retain = share_int
    val read = borrow_list
    return (read(values), x, moved, retain(share shared))
function make_result(value: Int) -> Result[Int, Bool]:
    effects []
    return Ok(value)
function result_callback() -> Result[Int, Bool]:
    val callback = make_result
    val stored = Shared(callback)
    val alias = stored
    assert stored == alias
    return stored.get()(7)
)LANG");
    check(interpret(m,"main",{Value::boolean(true)}).str()=="(11, 9, 4, 4, 7, 9)","higher-order function, field, list, generic and computed target");
    check(interpret(m,"main",{Value::boolean(false)}).str()=="(9, 9, 4, 4, 7, 9)","dynamic function selection");
    check(interpret(m,"no_arguments")==Value::boolean(true) && interpret(m,"from_tuple").str()=="4","zero arguments and tuple target");
    check(interpret(m,"ownership").str()=="(5, 6, \"hello\", 42)","indirect access modes and pipe input-first");
    check(interpret(m,"result_callback").elements[0].str()=="7","callable result type is not a pending Result obligation");
    rejects("E_ABI",[&]{interpret(m,"external");});
    rejects("E_ABI",[&]{emit_llvm_ir(m,"external");});
    const auto pure=std::string(R"LANG(function pure(x: Int) -> Int:
    effects []
    return x
function inferred(x: Int) -> Int:
    return x
function impure(x: Int) -> Int:
    return Shared(x).get()
function explicit_impure(x: Int) -> Int:
    effects [identity]
    return x
function consume(take x: Text) -> Text:
    effects []
    return x
function result(x: Int) -> Result[Int, Bool]:
    effects []
    return Ok(x)
)LANG");
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_EFFECT","    val callbacks: Array[(Int) -> Int effects [], 2] = Array(inferred, impure)\n"},
        {"E_EFFECT","    return\n    val callback: (Int) -> Int effects [] = impure\n"},
        {"E_EFFECT","    val callback: (Int) -> Int effects [] = impure\n"},
        {"E_EFFECT","    val callback: (Int) -> Int effects [] = explicit_impure\n"},
        {"E_INFER","    val callback: (Int) -> Int = pure\n"},
        {"E_ARGUMENT","    val callback = pure\n    ignore callback(x = 1)\n"},
        {"E_TYPE","    val callback = pure\n    ignore callback == callback\n"},
        {"E_TYPE","    val values = [pure]\n    ignore values == values\n"},
        {"E_ACCESS","    val callback = consume\n    ignore callback(\"text\")\n"},
        {"E_MOVE","    val callback = consume\n    val text = \"text\"\n    ignore callback(take text)\n    ignore text\n"},
        {"E_MUST_USE","    val callback = result\n    val pending = callback(1)\n"},
        {"E_TYPE","    val callback: (Bool) -> Int effects [] = pure\n"},
        {"E_TYPE","    val callback: (borrow Int) -> Int effects [] = pure\n"},
        {"E_TYPE","    val callback = pure\n    match callback:\n        case =callback:\n            pass\n        case _:\n            pass\n"}
    }) rejects(code,[&]{compile(pure+"function main():\n"+body);});
    rejects("E_EFFECT",[&]{compile(pure+R"LANG(function main() -> Int:
    effects []
    val callback: (Int) -> Int effects [identity] = pure
    return callback(1)
)LANG");});
    rejects("E_EFFECT",[&]{compile(pure+R"LANG(function main(callback: (Int) -> Int effects [identity]) -> Int:
    requires callback(1) == 1
    return 1
)LANG");});
    rejects("E_EFFECT",[&]{compile(pure+R"LANG(function check_callback(cb: (Int) -> Int effects []) -> Bool:
    return true
function main() -> Int:
    requires true or check_callback(impure)
    return 1
)LANG");});
    rejects("E_EFFECT",[&]{compile(pure+R"LANG(function main() -> Int:
    return 1
    val cb: (Int) -> Int effects [] = impure
)LANG");});
    auto minimal=compile(pure+R"LANG(function bump(inout x: Int):
    x += 1
function forward(x: Int) -> Int:
    return inferred(x)
function main() -> Int:
    var x = 6
    val change = bump
    change(inout x)
    val callbacks = Array(forward, inferred)
    return callbacks[0](x)
function published() -> Int:
    val callback = explicit_impure
    return callback(1)
)LANG");
    check(interpret(minimal,"main").str()=="7" && minimal.function("main").inferred_effects==0,
        "context-free named callbacks and local inout");
    check(minimal.function("published").inferred_effects==effect_identity,
        "named callback retains its published upper bound");
    auto automatic=compile(pure+R"LANG(function indirect(x: Int) -> Int:
    val f = impure
    return f(x)
function main() -> Int:
    val callback = indirect
    return callback(7)
function untouched():
    effects []
    val callback = impure
function unreachable():
    return
    val callback = impure
function bump_shared(inout x: Int):
    x = impure(x)
function change() -> Int:
    val callback = bump_shared
    var x = 8
    callback(inout x)
    return x
function mixed() -> Int:
    val forward = Array(inferred, impure)
    val reverse = [impure, inferred]
    return forward[1](3) + reverse[0](4)
function recur(x: Int) -> Int:
    if x == 0:
        return impure(x)
    return recur(x - 1)
function recursive() -> Int:
    val callback = recur
    return callback(3)
)LANG");
    for (auto name:{"main","mixed","change","recursive"})
        check(automatic.function(name).inferred_effects==effect_identity,"indirect inferred identity");
    check(interpret(automatic,"main").str()=="7" && interpret(automatic,"mixed").str()=="7" &&
        interpret(automatic,"change").str()=="8" && interpret(automatic,"recursive").str()=="0",
        "higher-order callback inference preserves execution");
    check(!automatic.function("untouched").inferred_effects && !automatic.function("unreachable").inferred_effects,
        "forming a function value does not execute its effects");
    rejects("E_EFFECT",[&]{compile(pure+R"LANG(function main() -> Int:
    effects []
    val callback = impure
    return callback(1)
)LANG");});
    auto both=compile(pure+R"LANG(function show(x: Int) -> Int:
    ignore stdout.write_line("hello")
    return x
function main() -> Int:
    val callbacks = Array(show, impure)
    return callbacks[0](7)
)LANG");
    check(both.function("main").inferred_effects==(effect_io|effect_identity),
        "table combines independent callback effects");
    std::string chain="function f0(x: Int) -> Int:\n    return Shared(x).get()\n";
    for (int i=1;i<=12;++i)
        chain+="function f"+std::to_string(i)+"(x: Int) -> Int:\n    val cb = f"+std::to_string(i-1)+"\n    return cb(x)\n";
    check(compile(chain).function("f12").inferred_effects==effect_identity,
        "long indirect chain propagates leaf permission");
    // A round per table would exhaust this budget. Use a constant
    // index as well: the element contract must include the other slot.
    std::string ring=R"LANG(function leaf(n: Int) -> Int:
    return Shared(n).get()
function pure(n: Int) -> Int:
    return n
function stored() -> Int:
    effects []
    val table = Array(leaf, pure)
    return 0
)LANG";
    constexpr int count=32;
    for (int i=0;i<count;++i) {
        ring+="function h"+std::to_string(i)+"(n: Int) -> Int:\n";
        if (!i) ring+="    if n == 0:\n        return leaf(n)\n";
        auto next="h"+std::to_string((i+1)%count);
        if (i%3==0) ring+="    val table = Array("+next+", pure)\n";
        if (i%3==1) ring+="    val table = ["+next+", pure]\n";
        if (i%3==2) ring+="    val table = array.fill("+next+", 2)\n";
        ring+="    return table[0](n - 1)\n";
    }
    ring+="function select() -> Int:\n    val table = Array(pure, h1)\n    return table[0](1)\n";
    auto program=frontend::parse(ring,"ring.lsyn");
    hir::Limits budget;
    budget.mir.effect_work=2048;
    auto checked_ring=hir::compile(program,budget);
    for (int i=0;i<count;++i)
        check(checked_ring.function("h"+std::to_string(i)).inferred_effects==effect_identity,
            "cold table ring infers all permissions within a linear work budget");
    check(checked_ring.function("select").inferred_effects==effect_identity &&
        !checked_ring.function("stored").inferred_effects && interpret(checked_ring,"select").str()=="1",
        "constant read uses the common contract, storage alone does not");
    rejects("E_EFFECT",[&]{compile(ring+R"LANG(function limited(n: Int) -> Int:
    effects []
    val table = Array(h1, pure)
    return table[0](n)
)LANG");});
    budget.mir.effect_work=16;
    rejects("E_LIMIT",[&]{hir::compile(program,budget);});
    auto aliases=compile(R"LANG(function first[T, U](x: T, y: U) -> T:
    return x
function main() -> Int:
    val f = first
    val g = first::[Int]
    val callbacks = Array(f::[Int, Bool], g::[Bool])
    return callbacks[1](7, false)
)LANG");
    check(interpret(aliases,"main").str()=="7","context-free specialized generic aliases");
    auto generic_callback=compile(R"LANG(function retain[T](x: T) -> T:
    return Shared(x).get()
function main() -> Int:
    val f = retain
    val callback = f::[Int]
    return callback(7)
)LANG");
    check(generic_callback.function("main").inferred_effects==effect_identity,
        "generic callback uses the concrete specialization's effects");
    auto widen=compile(pure+R"LANG(function make() -> (Int) -> Int effects [identity]:
    effects []
    val small = pure
    return small
function main() -> Int:
    return make()(7)
)LANG");
    check(widen.function("make").inferred_effects==0 && widen.function("main").inferred_effects==effect_identity,
        "reference creation is not invocation; widening uses static contract");
    check(interpret(widen,"main").str()=="7","widened reference executes original target");
    auto generic_widen=compile(pure+R"LANG(function apply[T](cb: (T) -> T effects [identity], value: T) -> T:
    return cb(value)
function select_callback[T](cb: (T) -> T effects []) -> (T) -> T effects []:
    return cb
function main() -> Int:
    val local = pure
    val first = apply(local, 1)
    val second = select_callback(inferred)
    return first + second(2)
)LANG");
    check(interpret(generic_widen,"main").str()=="3" && generic_widen.function("main").inferred_effects==effect_identity,
        "symbolic generic callable widening and contextual inferred ref");
    const auto adapt=std::string(R"LANG(function id(value: Int) -> Int:
    effects []
    return value
function change(inout x: Int) -> (Int) -> Int effects []:
    x += 1
    return id
function consume(take x: Int) -> (Int) -> Int effects []:
    return id
)LANG");
    check(run(adapt+R"LANG(function main() -> Int:
    var x = 1
    val cb: (Int) -> Int effects [identity] = x |> inout change
    return x
)LANG").str()=="2","contextual result widening must preserve pipe inout source place");
    rejects("E_MOVE",[&]{compile(adapt+R"LANG(function main() -> Int:
    val x = 1
    val cb: (Int) -> Int effects [identity] = x |> take consume
    return x
)LANG");});
    auto call_type=Type::callable({Type::big_integer()},Type::big_integer(),{},0);
    check(!call_type.contains_result() && !call_type.bigint_leaves() && call_type.contains_callable() &&
        !call_type.equality_defined(),"callable signature is not physically stored payload");
    auto raw=Value::callable(call_type,0);
    Function raw_constant{"bad",{},call_type,{{{},{{{0,call_type},Op::Constant,{},raw,{},{}}},{ExitKind::Return,0,{},{}}}},{}};
    rejects("E_MIR",[&]{VerifiedModule::verify({{raw_constant}});});
    // Backends require independent ABI/mode proof, not trust in HIR.
    auto i8=Type::natural(8);
    auto borrow_type=Type::callable({i8},i8,{ParameterMode::Borrow},0);
    Function target{"target",{{0,i8}},i8,{{{},{},{ExitKind::Return,0,{},{}}}},{}};
    target.borrowed_parameters={true};
    Function invoke{"invoke",{{0,i8}},i8,{{{},{
        {{1,borrow_type},Op::FunctionRef,{},{},"target",{}},
        {{2,i8},Op::CallIndirect,{1,0},{},{},{}}
    },{ExitKind::Return,2,{},{}}}},{}};
    auto verified=VerifiedModule::verify({{target,invoke}});
    auto number=Value::integer(i8,llvm::APInt(8,11));
    check(interpret(verified,"invoke",{number})==number,"direct verified MIR callable ABI");
    for (auto positions:{std::vector<std::uint32_t>{0},{1},{2},{1,1}}) {
        auto wrong=invoke;
        wrong.blocks[0].instructions[1].transferred=positions;
        rejects("E_MIR",[&]{VerifiedModule::verify({{target,wrong}});});
    }
    auto wrong_mode=invoke;
    wrong_mode.blocks[0].instructions[0].result.type=Type::callable({i8},i8,{},0);
    rejects("E_MIR",[&]{VerifiedModule::verify({{target,wrong_mode}});});
    auto wrong_target=invoke;
    wrong_target.blocks[0].instructions[0].callee="unknown";
    rejects("E_MIR",[&]{VerifiedModule::verify({{target,wrong_target}});});
    auto wrong_result=invoke;
    wrong_result.blocks[0].instructions[1].result.type=Type::boolean();
    rejects("E_MIR",[&]{VerifiedModule::verify({{target,wrong_result}});});
    auto broad_target=target;broad_target.effect_upper=effect_identity;
    rejects("E_EFFECT",[&]{VerifiedModule::verify({{broad_target,invoke}});});
    auto wider=borrow_type;wider.callable_effects=effect_identity;
    auto narrowing=invoke;
    auto& instructions=narrowing.blocks[0].instructions;
    instructions[0].result.type=wider;
    instructions.insert(instructions.begin()+1,Instruction{{3,borrow_type},Op::FunctionWiden,{1},{},{},{}});
    instructions[2].operands[0]=3;
    rejects("E_MIR",[&]{VerifiedModule::verify({{target,narrowing}});});
}

void initializer_peer_lambda_inputs() {
    const auto source=std::string(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function identity[T](value: T) -> T:
    return value
function wrap[T](value: T) -> List[T]:
    return [value]
function backward() -> List[List[Int]]:
    val keep = x => x > 0
    val items = retain([], keep)
    val a = items
    val b = identity(a)
    val rows = [a, b, [42]]
    return rows
function backward_return() -> List[Int]:
    val keep = x => x > 0
    val items = [] |> retain(it, keep)
    val a = identity(items)
    return a
function backward_peer():
    val keep = x => x > 0
    val items = retain([], keep)
    if true:
        val items = [false]
        val inner = [items, [true]]
    val rows = Array(items, [42])
    assert rows == Array([ ], [42])
function backward_match():
    val keep = x => x > 0
    val items = retain([], keep)
    val rows = match true:
        case true:
            items
        case false:
            [42]
    assert rows == []
function groups() -> List[List[Int]]:
    val keep = x => x > 0
    val fallback = wrap(42)
    val values = [retain([], keep), fallback]
    return values
function rev() -> Array[List[Int], 2]:
    val keep = x => x > 0
    val first = 42 |> wrap |> identity
    var second = first
    second = [43]
    val values = Array(second, [] |> retain(it, keep))
    return values
function local() -> List[Int]:
    val values = match true:
        case true:
            val keep = x => x > 0
            retain([], keep)
        case false:
            val source = wrap(42)
            val other = identity(source)
            other
    return values
function shadow() -> List[List[Int]]:
    val keep = x => x > 0
    val n = 42
    val other = wrap(n)
    if true:
        val n = false
        val wrap = (x: Bool) => [x]
        val values = [retain([], keep), other]
        return values
    return []
function produce(inout calls: Int) -> List[Int]:
    calls += 1
    return [42]
function once() -> (List[List[Int]], Int):
    var calls = 0
    val keep = x => x > 0
    val source = produce(inout calls)
    val a = identity(source)
    val b = identity(a)
    val values = [retain([], keep), b, a, b]
    return (values, calls)
)LANG");
    auto m=compile(source);
    for (const auto& [name,expected]:std::vector<std::pair<std::string,std::string>>{
        {"backward","[[], [], [42]]"},{"backward_return","[]"},
        {"groups","[[], [42]]"},{"rev","Array[List[Int], 2]([43], [])"},{"local","[]"},
        {"shadow","[[], [42]]"},{"once","([[], [42], [42], [42]], 1)"}
    }) check(interpret(m,name).str()==expected,"initializer uses its original scope without evaluating aliases");
    for (auto tail:{"    val a = [items, [42]]\n    val b = [items, [false]]\n",
                   "    val a = items\n    val b = [items, a]\n",
                   "    if true:\n        val items = [false]\n        val b = [items, [true]]\n"})
        rejects("E_INFER",[&]{compile(source+"function bad():\n    val keep = x => true\n"
            "    val items = retain([], keep)\n"+tail);});
    for (auto expr:{"identity([])","identity(retain([], keep))","retain([], keep)"})
        rejects("E_INFER",[&]{compile(source+"function bad():\n    val keep = x => true\n    val a = "+expr+
                                         "\n    val b = identity(a)\n    val values = [retain([], keep), b]\n");});
    rejects("E_INFER",[&]{compile(source+"function bad():\n    val keep = x => true\n"
        "    val wrap = (n: Int) => [false]\n    val a = wrap(1)\n    val values = [retain([], keep), a]\n");});
    rejects("E_TYPE",[&]{compile(source+"function bad():\n    val keep = x => Shared(x).get() == x\n"
        "    val a = wrap(42)\n    val values = [retain([], keep), a]\n");});
}

void generic_peer_lambda_inputs() {
    const auto source=std::string(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function identity[T](value: T) -> T:
    return value
function wrap[T](value: T) -> List[T]:
    return [value]
function pick[A, B](first: A, second: B) -> B:
    return second
function same[T](a: T, b: T) -> T:
    return b
function groups() -> List[List[Int]]:
    val keep = x => x > 0
    val values = [retain([], keep), identity([42])]
    return values
function rev() -> Array[List[Int], 2]:
    val keep = x => x > 0
    val values = Array(42 |> wrap |> identity, [] |> retain(it, keep))
    return values
function nested() -> List[(Bool, List[Int])]:
    val keep = x => x > 0
    val values = [(true, retain([], keep)), (false, pick(second = identity(wrap(42)), first = true))]
    return values
function arm() -> List[Int]:
    val keep = x => x > 0
    val values = match true:
        case true:
            retain([], keep)
        case false:
            identity([42])
    return values
function local() -> List[Int]:
    val values = match false:
        case true:
            [42] |> identity
        case false:
            val keep = x => x > 0
            retain([], keep)
    return values
function produce[T](inout count: Int, x: T) -> List[T]:
    count += 1
    return [x]
function once() -> (List[List[Int]], Int):
    var calls = 0
    val keep = x => x > 0
    val values = [retain([], keep), produce(inout calls, 42), retain([], keep)]
    return (values, calls)
function narrow() -> List[List[UInt[8]]]:
    val n: UInt[8] = 2
    val keep = x => x > 0
    val items = [retain([], keep), wrap(same(1, n))]
    return items
function gather[S: Iterable[C], C: Iterator[T], T](source: S) -> List[T]:
    var out: List[T] = []
    for item in source:
        out.append(item)
    return out
function interface_peer() -> List[List[Int]]:
    val keep = x => x > 0
    val values = [retain([], keep), gather([42])]
    return values
function known() -> List[List[Int]]:
    val keep = x => x > 0
    val values = [retain([], keep), identity::[List[Int]]([])]
    return values
function numbers() -> List[List[Int]]:
    val keep = x => x > 0
    val values = [retain([], keep), wrap(-42), wrap(40 + 2)]
    return values
function decimals() -> List[List[Float[64]]]:
    val keep = x => x > 0.0
    val values = [retain([], keep), wrap(-1.25)]
    return values
)LANG");
    auto m=compile(source);
    for (const auto& [name,expected]:std::vector<std::pair<std::string,std::string>>{
        {"groups","[[], [42]]"},{"rev","Array[List[Int], 2]([42], [])"},{"nested","[(true, []), (false, [42])]"},
        {"arm","[]"},{"local","[]"},{"once","([[], [42], []], 1)"},{"narrow","[[], [2]]"},
        {"interface_peer","[[], [42]]"},{"known","[[], []]"},{"numbers","[[], [-42], [42]]"},{"decimals","[[], [-1.25]]"}
    }) check(interpret(m,name).str()==expected,"generic peer derives result from independent arguments");
    for (auto expr:{"identity([])","identity(retain([], keep))","identity([42]), identity([true])","gather([])"})
        rejects("E_INFER",[&]{compile(source+"function bad():\n    val keep = x => true\n"
                                         "    val values = [retain([], keep), "+expr+"]\n");});
    rejects("E_INFER",[&]{compile(source+"function bad():\n    val keep = x => true\n"
        "    val identity = (n: Int) => [false]\n    val values = [retain([], keep), identity(1)]\n");});
    rejects("E_TYPE",[&]{compile(source+"function bad():\n    val keep = x => Shared(x).get() == x\n"
                                         "    val values = [retain([], keep), identity([42])]\n");});
}

void collection_peer_lambda_inputs() {
    const auto source=std::string(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function identity[T](value: T) -> T:
    return value
function groups() -> List[List[Int]]:
    val keep = x => x > 0
    val values = [retain([], keep), [42]]
    return values
function rev() -> Array[List[Int], 2]:
    val keep = x => x > 0
    val values = Array([42], [] |> retain(it, keep))
    return values
function nested() -> List[(Bool, List[Int])]:
    val keep = x => x > 0
    val values = identity([(true, identity(retain([], keep))), (false, [42])])
    return values
function deep() -> List[List[List[Int]]]:
    val keep = x => x > 0
    val values = [[retain([], keep)], [[42]]]
    return values
function multi() -> (Int, Int):
    val other: (Int) -> Int effects [] = (x: Int) => x
    val inc = x => x + 1
    val dec = x => x - 1
    val ops = Array(inc, other, dec)
    val a = ops[0]
    val b = ops[2]
    return (a(41), b(43))
function produce(inout calls: Int) -> List[Int]:
    calls += 1
    return [42]
function once() -> (List[List[Int]], Int):
    var calls = 0
    val keep = x => x > 0
    val values = [retain([], keep), produce(inout calls), retain([], keep)]
    return (values, calls)
function narrow() -> List[List[UInt[8]]]:
    val bytes: List[UInt[8]] = [2]
    val keep = x => x > 0
    val items = [retain(bytes, keep), [1]]
    return items
)LANG");
    auto m=compile(source);
    for (const auto& [name,expected]:std::vector<std::pair<std::string,std::string>>{
        {"groups","[[], [42]]"},{"rev","Array[List[Int], 2]([42], [])"},{"nested","[(true, []), (false, [42])]"},
        {"deep","[[[]], [[42]]]"},{"multi","(42, 42)"},{"once","([[], [42], []], 1)"},{"narrow","[[2], [1]]"}
    }) check(interpret(m,name).str()==expected,"collection peers supply only missing callback inputs");
    for (auto expr:{"[retain([], keep), []]","[retain([], keep), retain([], keep)]",
                    "Array([42], retain([], keep), [true])","[retain([], keep), [true], [42]]",
                    "(retain([], keep), [42])"})
        rejects("E_INFER",[&]{compile(source+"function bad():\n    val keep = x => true\n    val values = "+expr+"\n");});
    rejects("E_TYPE",[&]{compile(source+"function bad():\n    val keep = x => Shared(x).get() == x\n"
                                         "    val values = [retain([], keep), [42]]\n");});
}

void peer_lambda_inputs() {
    const auto source=std::string(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function identity[T](value: T) -> T:
    return value
function inferred() -> List[Int]:
    val positive = x => x > 0
    val items = match true:
        case true:
            retain([], positive)
        case false:
            [42]
    return items
function reversed() -> List[Int]:
    val positive = x => x > 0
    var items = match false:
        case true:
            [42]
        case false:
            [] |> retain(it, positive)
    return items
function local() -> List[Int]:
    val items = match true:
        case true:
            val positive = x => x > 0
            retain([], positive)
        case false:
            [42]
    return items
function nested() -> (List[Int], Bool):
    val positive = x => x > 0
    val items = match false:
        case true:
            ([42], false)
        case false:
            match true:
                case true:
                    (identity(retain([], positive)), true)
                case false:
                    ([43], false)
    return items
function direct() -> Int:
    val inc = x => x + 1
    val other: (Int) -> Int effects [] = (x: Int) => x
    val f = match true:
        case true:
            inc
        case false:
            other
    return f(41)
function produce(inout calls: Int) -> List[Int]:
    calls += 1
    return [42]
function once(flag: Bool) -> (List[Int], Int):
    var calls = 0
    val positive = x => x > 0
    val items = match flag:
        case true:
            retain([], positive)
        case false:
            produce(inout calls)
    return (items, calls)
function run_once() -> ((List[Int], Int), (List[Int], Int)):
    return (once(true), once(false))
function fallback() -> List[Int]:
    val other = [42]
    val positive = x => x > 0
    val items = match true:
        case true:
            retain([], positive)
        case false:
            other
    return items
function late() -> List[Int]:
    val positive = x => x > 0
    val items = match true:
        case true:
            retain([], positive)
        case false:
            val other = [42]
            other
    return items
function narrow() -> List[UInt[8]]:
    val bytes: List[UInt[8]] = [2]
    val keep = x => x > 0
    val items = match true:
        case true:
            retain(bytes, keep)
        case false:
            [1]
    return items
)LANG");
    auto m=compile(source);
    for (const auto& [name,expected]:std::vector<std::pair<std::string,std::string>>{
        {"inferred","[]"},{"reversed","[]"},{"local","[]"},{"nested","([], true)"},{"direct","42"},
        {"run_once","(([], 0), ([42], 1))"},{"fallback","[]"},{"late","[]"},{"narrow","[2]"}
    }) check(interpret(m,name).str()==expected,"match peer supplies only missing callback inputs");
    for (auto body:{
        "    val items = match true:\n        case true:\n            retain([], keep)\n        case false:\n            []\n",
        "    val items = match true:\n        case true:\n            retain([], keep)\n        case false:\n            retain([], keep)\n",
        "    val items = match 1:\n        case 0:\n            retain([], keep)\n        case 1:\n            [1]\n        case _:\n            [false]\n",
        "    val other: List[Int] = [1]\n    val items = match true:\n        case true:\n            retain([], keep)\n        case val other:\n            other\n",
        "    val items = match true:\n        case true:\n            val keep = (x: Int) => true\n            retain([], keep)\n        case false:\n            [1]\n",
    }) rejects("E_INFER",[&]{compile(source+"function bad():\n    val keep = x => true\n"+body);});
}

void match_lambda_inputs() {
    const auto source=std::string(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function identity[T](value: T) -> T:
    return value
function returned() -> List[Int]:
    val positive = x => x > 0
    return match true:
        case true:
            retain([], positive)
        case false:
            []
function bound() -> List[Int]:
    val items: List[Int] = match true:
        case true:
            val positive = x => x > 0
            retain([], positive)
        case false:
            []
    return items
function nested() -> (List[Int], Bool):
    val positive = x => x > 0
    return match true:
        case true:
            match false:
                case true:
                    ([], false)
                case false:
                    (identity(retain([], positive)), true)
        case false:
            ([], false)
function index(inout calls: Int) -> Int:
    calls += 1
    return 0
function assigned() -> (List[List[Int]], Int):
    var calls = 0
    var items: List[List[Int]] = [[1]]
    val positive = x => x > 0
    items[index(inout calls)] = match true:
        case val items if items:
            retain([], positive)
        case _:
            [2]
    return (items, calls)
function local() -> List[Int]:
    var items: List[Int] = [1]
    items = match true:
        case val items if items:
            val positive = x => x > 0
            retain([], positive)
        case _:
            [2]
    return items
function direct() -> Int:
    val inc = x => x + 1
    val f: (Int) -> Int effects [] = match true:
        case true:
            inc
        case false:
            (x: Int) => x
    return f(41)
function augmented() -> List[Int]:
    val positive = x => x > 0
    var items: List[Int] = match false:
        case true:
            []
        case false:
            [42]
    items += match true:
        case true:
            [] |> retain(it, positive)
        case false:
            []
    return items
function pass_value[T](f: (T) -> T effects []) -> T:
    return f(true)
function check_flag() -> Bool:
    val id = x => x
    assert match true:
        case true:
            pass_value(id)
        case false:
            false
    return true
)LANG");
    auto m=compile(source);
    for (const auto& [name,expected]:std::vector<std::pair<std::string,std::string>>{
        {"returned","[]"},{"bound","[]"},{"nested","([], true)"},{"assigned","([[]], 1)"},
        {"local","[]"},{"direct","42"},{"augmented","[42]"},{"check_flag","true"}
    }) check(interpret(m,name).str()==expected,"match tail supplies callback inputs in its own scope");
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_INFER","    return match retain([], keep):\n        case _:\n            []\n"},
        {"E_INFER","    return match true:\n        case true:\n            ignore retain([], keep)\n            []\n        case false:\n            []\n"},
        {"E_INFER","    return match true:\n        case true:\n            val keep = (x: Int) => true\n            retain([], keep)\n        case false:\n            []\n"},
        {"E_TYPE","    return match true:\n        case true:\n            retain([false], keep)\n        case false:\n            []\n"},
        {"E_INFER","    return match true:\n        case true if retain([], keep) == []:\n            []\n        case _:\n            []\n"},
    }) rejects(code,[&]{compile(source+"function bad() -> List[Int]:\n    val keep = x => true\n"+body);});
}

void assignment_lambda_inputs() {
    const auto source=std::string(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function identity[T](value: T) -> T:
    return value
struct Box:
    var items: List[List[Int]]
function index(inout calls: Int) -> Int:
    calls += 1
    return 0
function indexed() -> (List[List[Int]], Int):
    var calls = 0
    var boxes = Array(Box([[1]]))
    val positive = x => x > 0
    boxes[index(inout calls)].items[index(inout calls)] = identity(retain([], positive))
    return (boxes[0].items, calls)
function read[T](f: (T) -> T effects []) -> T:
    return f(1)
function sample() -> Int:
    var number = 1
    val inc = x => x + 1
    number += read(inc)
    return number
function extend_list() -> List[Int]:
    var items = [42]
    val positive = x => x > 0
    items += retain([], positive)
    return items
function earlier() -> List[Int]:
    var items = [1]
    val positive = x => x > 0
    items = [] |> retain(it, positive)
    return items
function later() -> List[Int]:
    val positive = x => x > 0
    var items = [1]
    items = retain([], positive)
    return items
function field() -> List[List[Int]]:
    val positive = x => x > 0
    var box: Box = Box([[1]])
    box.items = [retain([], positive)]
    return box.items
function direct() -> Int:
    var action = (n: Int) => n
    val inc = x => x + 1
    action = inc
    return action(41)
function shadow() -> List[Bool]:
    var items = [1]
    val test = x => not x
    if true:
        var items: List[Bool] = []
        items = retain([], test)
        return items
    return []
)LANG");
    auto m=compile(source);
    for (const auto& [name,expected]:std::vector<std::pair<std::string,std::string>>{
        {"sample","3"},{"extend_list","[42]"},{"earlier","[]"},{"later","[]"},{"field","[[]]"},{"indexed","([[]], 2)"},{"direct","42"},{"shadow","[]"}
    }) check(interpret(m,name).str()==expected,"assignment target supplies lambda input without evaluating indices");
    for (auto op:{"<<=",">>=","**="}) rejects("E_INFER",[&]{
        compile(source+"function independent():\n    var number = 1\n    val inc = x => x + 1\n    number "+op+" read(inc)\n");
    });
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_MUTABILITY","    val items: List[Int] = []\n    val keep = x => x > 0\n    items = retain([], keep)\n"},
        {"E_TYPE","    var items: List[Bool] = []\n    val keep = x => x > 0\n    items = retain([], keep)\n"},
        {"E_TYPE","    var items: List[Int] = []\n    val keep = x => Shared(x).get() == x\n    items = retain([], keep)\n"},
        {"E_TYPE","    var box = Box([[1]])\n    val keep = x => true\n    box.items[false] = retain([], keep)\n"},
        {"E_INFER","    var items = [1]\n    val keep = x => true\n    if true:\n        var items = [keep]\n        items = retain([], keep)\n"},
    }) rejects(code,[&]{compile(source+"function bad():\n"+body);});
}

void aggregate_lambda_inputs() {
    const auto source=std::string(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function identity[T](value: T) -> T:
    return value
function groups() -> List[List[Int]]:
    val keep = x => x > 0
    return [retain([], keep)]
function pair() -> (List[Int], List[Bool]):
    val keep = x => x > 0
    val truth = y => y
    return (retain([], keep), retain([], truth))
function fields() -> record(a: List[Int], z: List[Bool]):
    val keep = x => x > 0
    val truth = y => y
    return record(z = retain([], truth), a = retain([], keep))
function arrays() -> Array[List[Int], 1]:
    val keep = x => x > 0
    return Array(retain([], keep))
function typed() -> Bool:
    val keep = x => x > 0
    val values = Array::[List[Int], 1](retain([], keep))
    return values[0] == []
function mixed() -> List[(Bool, List[Int])]:
    val keep = x => x > 0
    return identity([(true, [] |> retain(it, keep) |> identity)])
function funcs() -> List[(Int) -> Int effects []]:
    val inc = x => x + 1
    return [inc]
function direct() -> Int:
    val add = x => x + 1
    val pair: (Bool, (Int) -> Int effects []) = (true, add)
    val f = pair[1]
    return f(41)
)LANG");
    auto m=compile(source);
    for (const auto& [name,expected]:std::vector<std::pair<std::string,std::string>>{
        {"groups","[[]]"},{"pair","([], [])"},{"fields","record(a = [], z = [])"},
        {"arrays","Array[List[Int], 1]([])"},{"typed","true"},{"mixed","[(true, [])]"},{"direct","42"}
    }) check(interpret(m,name).str()==expected,"aggregate projects expected type into lambda use");
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_TYPE","    val keep = x => true\n    return [retain([true], keep)]\n"},
        {"E_TYPE","    val keep = x => x\n    return [retain([], keep)]\n"},
        {"E_TYPE","    val keep = x => Shared(x).get() == x\n    return [retain([], keep)]\n"},
        {"E_INFER","    val keep = x => true\n    val tmp = [retain([], keep)]\n    return []\n"},
        {"E_INFER","    val keep = x => true\n    if true:\n        val keep = (x: Int) => true\n        return [retain([], keep)]\n    return []\n"},
    }) rejects(code,[&]{compile(source+"function bad() -> List[List[Int]]:\n"+body);});
}

void nested_contextual_lambda_inputs() {
    const auto source=std::string(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function identity[T](value: T) -> T:
    return value
function wrap[T](item: T) -> List[T]:
    return [item]
function second[A, B](a: A, b: B) -> B:
    return b
function accept(values: List[Int]) -> Bool:
    return values == []
function nested() -> List[List[Int]]:
    val keep = x => x > 0
    return wrap(identity(retain([], keep)))
function piped() -> List[List[Int]]:
    val keep = x => x > 0
    return [] |> retain(it, keep) |> identity |> wrap
function named() -> List[Int]:
    val keep = x => x > 0
    return second(b = retain(f = keep, items = []), a = true)
function changed() -> Bool:
    val keep = x => x > 0
    return accept(retain([], keep))
function binding() -> Bool:
    val keep = x => x > 0
    val values: List[Int] = identity(retain([], keep))
    return values == []
function choose[T](value: T, fallback: T) -> T:
    return value
function sibling() -> Bool:
    val keep = x => x > 0
    val fallback: List[Int] = []
    val values = choose(retain([], keep), fallback)
    return values == []
)LANG");
    auto m=compile(source);
    for (auto name:{"nested","piped"})
        check(interpret(m,name).str()=="[[]]","nested expected type projects through wrappers");
    for (auto name:{"changed","binding","sibling"})
        check(interpret(m,name).str()=="true","outer argument determines nested callback input");
    check(interpret(m,"named").str()=="[]","named argument selects the right type parameter");
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_INFER","    return second(retain([], keep), true)\n"},
        {"E_INFER","    val accept = (x: List[Bool]) => true\n    return accept(retain([], keep))\n"},
        {"E_TYPE","    return accept(retain([true], keep))\n"},
        {"E_TYPE","    return identity(accept(retain([], keep)))\n"},
    }) rejects(code,[&]{compile(source+"function bad() -> Bool:\n    val keep = x => Shared(x).get() == x\n"+body);});
}

void contextual_lambda_inputs() {
    const auto source=std::string(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function direct() -> (Int) -> Int effects []:
    val inc = x => x + 1
    return inc
function passthrough[T](f: (T) -> T effects []) -> (T) -> T effects []:
    return f
function indirect() -> (Int) -> Int effects []:
    val inc = x => x + 1
    return passthrough(inc)
function local_result() -> Bool:
    val even = x => x % 2 == 0
    val values = do -> List[Int]:
        return retain([], even)
    return values == []
function empty() -> List[Int]:
    val even = x => x % 2 == 0
    return retain([], even)
function piped() -> List[Int]:
    val even = x => x % 2 == 0
    return [] |> retain(it, even)
function sample() -> (Int, Int, Int, Int):
    val a = direct()
    val b = indirect()
    val inc = x => x + 1
    val c: (Int) -> Int effects [] = inc
    val step = x => x + 1
    var d: (Int) -> Int effects [] = passthrough(f = step)
    return (a(41), b(41), c(41), d(41))
function identity[T](v: T) -> T:
    return v
function wrapped() -> (Int) -> Int effects []:
    val inc = x => x + 1
    return inc |> identity
)LANG");
    auto m=compile(source);
    check(interpret(m,"local_result").str()=="true","local block supplies its own result type");
    check(interpret(m,"sample").str()=="(42, 42, 42, 42)","returned and bound callable inputs");
    for (auto name:{"empty","piped"})
        check(interpret(m,name).str()=="[]","empty source uses the result element type");
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_TYPE","    val f = x => x\n    return retain([], f)\n"},
        {"E_TYPE","    val f = x => true\n    return retain([true], f)\n"},
        {"E_TYPE","    val f = (x: Bool) => x\n    return retain([], f)\n"},
        {"E_INFER","    val f = x => true\n    ignore retain([], f)\n    return []\n"},
        {"E_INFER","    val f = x => true\n    if true:\n        val f = (x: Int) => true\n        return retain([], f)\n    return []\n"},
    }) rejects(code,[&]{compile(source+"function bad() -> List[Int]:\n"+body);});
}

void chained_lambda_inputs() {
    const auto source=std::string(R"LANG(function wrap[T](item: T) -> List[T]:
    return [item]
function produce(inout calls: Int) -> Int:
    calls += 1
    return 41
function transform[S: Iterable[C], C: Iterator[T], T, U](items: S, f: (T) -> U effects []) -> List[U]:
    var results: List[U] = []
    for item in items:
        results.append(f(item))
    return results
function once() -> (Int, Int):
    var calls = 0
    var offset = 1
    val inc = x => x + offset
    offset = 10
    val out = transform(wrap(produce(inout calls)), inc)
    return (out[0], calls)
function changed() -> List[Bool]:
    val test = x => x > 0
    val invert = x => not x
    return transform(transform(wrap(1), test), invert)
function named() -> List[Int]:
    val inc = x => x + 1
    return transform(f = inc, items = wrap(item = 41))
function piped() -> List[Int]:
    val inc = x => x + 1
    return 41 |> wrap |> transform(it, inc)
function later() -> List[Int]:
    val inc = x => x + 1
    val values = wrap(41)
    return transform(values, inc)
)LANG");
    auto m=compile(source);
    for (auto name:{"named","piped","later"})
        check(interpret(m,name).str()=="[42]","nested generic call gives the callback input");
    check(interpret(m,"changed").str()=="[false]","nested transform changes element type");
    check(interpret(m,"once").str()=="(42, 1)","nested factory executes once after capture");
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_TYPE","    val f = x => Shared(x).get()\n    ignore transform(wrap(42), f)\n"},
        {"E_TYPE","    val f = x => x\n    ignore transform(wrap(42), f)\n    ignore transform(wrap(true), f)\n"},
        {"E_INFER","    val f = x => x\n    ignore transform(wrap(f), f)\n"},
        {"E_INFER","    val f = x => x\n    if true:\n        val wrap = (n: Int) => [true]\n        ignore transform(1 |> wrap, f)\n"},
    }) rejects(code,[&]{compile(source+"function bad():\n"+body);});
}

void iterable_lambda_inputs() {
    const auto source=std::string(R"LANG(struct Countdown:
    number: Int[32]
impl Iterator[Int[32]] for Countdown:
    function next(self: Self) -> Option[(Int[32], Self)]:
        if self.number <= 0:
            return None
        return Some((self.number, Countdown(self.number - 1)))
struct Source:
    number: Int[32]
impl Iterable[Countdown] for Source:
    function iter(self: Self) -> Countdown:
        return Countdown(self.number)
function collect[S: Iterable[C], C: Iterator[T], T, U](source: S, transform: (T) -> U effects []) -> List[U]:
    var result: List[U] = []
    for value in source:
        result.append(transform(value))
    return result
function custom(values: Source) -> List[Int[32]]:
    val inc = x => x + 1
    return collect(values, inc)
function direct() -> List[Int[32]]:
    val inc = x => x + 1
    return collect(Source(3), inc)
function make(inout n: Int) -> Source:
    n += 1
    return Source(2)
function once() -> Int:
    var n = 0
    val inc = x => x + 1
    ignore collect(make(inout n), inc)
    return n
function named(n: UInt[8]) -> List[UInt[8]]:
    val id = x => x
    return collect(transform = id, source = range(stop = n, step = 2))
function descending() -> List[Int]:
    val inc = x => x + 1
    return range(4, 0, -1) |> collect(it, inc)
function later() -> List[Int]:
    val inc = x => x + 1
    val values = range(4)
    return collect(values, inc)
function array() -> List[Int]:
    val inc = x => x + 1
    return collect(Array(1,2), inc)
function from_local() -> List[Int[32]]:
    return custom(Source(3))
)LANG");
    auto m=compile(source);
    for (auto name:{"direct","from_local"})
        check(interpret(m,name).str()=="[4, 3, 2]","derive input through user-defined iter and next");
    check(interpret(m,"once").str()=="1","source factory executes only at call site");
    check(interpret(m,"named",{Value::integer(Type::natural(8),llvm::APInt(8,5))}).str()=="[0, 2, 4]",
        "named range stop determines item width independently of stride");
    check(interpret(m,"descending").str()=="[5, 4, 3, 2]","pipeline with negative stride");
    check(interpret(m,"later").str()=="[1, 2, 3, 4]","later range binding");
    check(interpret(m,"array").str()=="[2, 3]","array literal as iterable source");
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_TYPE","    val f = x => Shared(x).get()\n    ignore collect(range(2), f)\n"},
        {"E_TYPE","    val f = x => x\n    ignore collect(range(2), f)\n    ignore collect([true], f)\n"},
        {"E_INTERFACE","    val f = x => x\n    ignore collect(true, f)\n"},
        {"E_INFER","    val f = x => x\n    if true:\n        val range = (n: Int) => [true]\n        ignore collect(range(2), f)\n"},
    }) rejects(code,[&]{compile(source+"function test(n: Int):\n"+body);});
}

void passed_lambda_inputs() {
    auto m=compile(R"LANG(type Transform = (Int) -> Int effects []
function apply(f: Transform, n: Int) -> Int:
    return f(n)
function transform[T, U](f: (T) -> U effects [], x: T) -> U:
    return f(x)
function plain() -> Int:
    val inc = x => x + 1
    return apply(inc, 41)
function named(n: Int) -> Int:
    val inc = x => x + 1
    return apply(n = n, f = inc)
function generic(n: Int) -> Int:
    val inc = x => x + 1
    return transform(inc, n)
function literal() -> Int:
    val inc = x => x + 1
    return transform(inc, 41)
function pipe(n: Int) -> Int:
    val inc = x => x + 1
    return n |> transform(inc, it)
function callback_pipe(n: Int) -> Int:
    val inc = x => x + 1
    return inc |> apply(it, n)
function snapshot(n: Int) -> Int:
    var offset = 1
    val inc = x => x + offset
    offset = 0
    if n > 0:
        return apply(inc, n)
    return 0
function indirect(n: Int) -> Int:
    val use = apply
    val inc = x => x + 1
    return use(inc, n)
function narrow() -> UInt[8]:
    val id = x => x
    return transform::[UInt[8]](id, 42)
function fold(combine: (Int, Int) -> Int effects []) -> Int:
    return combine(40, 2)
function partial() -> Int:
    val add = (a: Int, b) => a + b
    return fold(add)
function allow(f: (Int) -> Int effects [identity]) -> Int:
    return f(42)
function effect() -> Int:
    val fresh = x => Shared(x).get()
    return allow(fresh)
function generic_list[T, U](items: List[T], f: (T) -> U effects []) -> U:
    return f(items[0])
function literal_list() -> Int:
    val inc = x => x + 1
    return generic_list([41, 2], inc)
function shadow(n: Int) -> Int:
    val inc = x => x + 1
    if n < 0:
        val inc = v => v
        return apply(inc, 0)
    return apply(inc, n)
function both(f: (Int) -> Int effects [], g: (Bool) -> Bool effects []) -> Int:
    if g(true):
        return f(41)
    return 0
function pair() -> Int:
    val inc = x => x + 1
    val truth = x => x
    return both(g = truth, f = inc)
function limit(f: (UInt[8]) -> UInt[8] effects []) -> UInt[8]:
    return f(42)
function numbers() -> UInt[8]:
    val id = x => x
    ignore id(1)
    return limit(id)
function borrow_apply(f: (borrow Int) -> Int effects []) -> Int:
    return f(42)
function use_borrow() -> Int:
    val id: (borrow Int) -> Int effects [] = x => x
    return borrow_apply(id)
)LANG");
    for (auto name:{"plain","literal","narrow","partial","effect","literal_list","pair","numbers","use_borrow"})
        check(interpret(m,name).str()=="42","input inferred from known callback or generic sibling");
    for (auto name:{"named","generic","pipe","callback_pipe","snapshot","indirect","shadow"})
        check(interpret(m,name,{integer("41")}).str()=="42","callback positions, capture, lexical and local calls");
    check(m.function("effect").inferred_effects==effect_identity && !m.function("plain").inferred_effects,
        "passing a callback preserves its inferred effects");
    const auto header=std::string(R"LANG(function apply(f: (Int) -> Int effects [], n: Int) -> Int:
    return f(n)
function borrow_apply(f: (borrow Int) -> Int effects []) -> Int:
    return f(42)
function main() -> Int:
)LANG");
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_INFER","    val f = x => x\n    return borrow_apply(f)\n"},
        {"E_TYPE","    val f = x => true\n    return apply(f, 1)\n"},
        {"E_TYPE","    val f = x => Shared(x).get()\n    return apply(f, 1)\n"},
        {"E_INFER","    val f = x => x\n    if true:\n        val f = (y: Int) => y\n        return apply(f, 1)\n    return 0\n"},
        {"E_INFER","    val f = x => x\n    if true:\n        val apply = (a: Int, b: Int) => a\n        return apply(f, 1)\n    return 0\n"},
    }) rejects(code,[&]{compile(header+body);});
}

void nested_lambda_inputs() {
    auto m=compile(R"LANG(function branches(n: Int) -> Int:
    var offset = 1
    val inc = x => x + offset
    offset = 10
    if n < 0:
        val inc = x => x
        ignore inc("shadow")
        return 0
    else:
        return inc(n)
function loop(n: Int) -> Int:
    val inc = x => x + 1
    var total = 0
    for i in range(n):
        if i > 0:
            total += inc(i)
    return total
function narrow(n: UInt[8]) -> UInt[8]:
    val id = v => v
    for i in range(0, n):
        return id(i)
    return 0
function items(values: List[Int]) -> Int:
    val inc = v => v + 1
    for values in values:
        return inc(values)
    return 0
function countdown(n: Int) -> Int:
    val dec = v => v - 1
    var left = n
    while left > 0:
        left = dec(left)
    return left
function guarded(n: Int) -> Int:
    val pos = x => x > 0
    return match n:
        case _ if pos(n):
            val inc = x => x + 1
            inc(n)
        case _:
            0
function capture(n: Int) -> Int:
    val send = x => Shared(x).get()
    return match n:
        case 0:
            0
        case _:
            send(n)
function maybe(n: Option[Int]) -> Int:
    val inc = x => x + 1
    return match n:
        case Some(val value):
            inc(value)
        case None:
            0
function option_test() -> Int:
    return maybe(Some(41))
function list_test() -> Int:
    val inc = x => x + 1
    for i in [41, 42]:
        return inc(i)
    return 0
function hide(n: Int) -> Int:
    val f = x => x + 1
    for f in range(2):
        ignore f
    if n > 0:
        val n = 41
        return f(n)
    return 0
function outer(n: Text) -> Int:
    val inc = x => x + 1
    if true:
        val n = 41
        return inc(n)
    return 0
)LANG");
    for (auto name:{"branches","guarded","hide"})
        check(interpret(m,name,{integer("41")}).str()=="42","nested call preserves snapshot and lexical binding");
    check(interpret(m,"branches",{integer("-1")}).str()=="0","sibling branch has independent callback");
    check(interpret(m,"loop",{integer("4")}).str()=="9","range item inside conditional");
    check(interpret(m,"narrow",{Value::integer(Type::natural(8),llvm::APInt(8,4))}).str()=="0",
        "range item retains endpoint width");
    auto list=Value::list(Type::list(Type::big_integer()),{integer("41")});
    check(interpret(m,"items",{list}).str()=="42" && interpret(m,"list_test").str()=="42",
        "loop source resolved before introducing item name");
    check(interpret(m,"countdown",{integer("3")}).str()=="0","while local initialized from parameter");
    check(interpret(m,"option_test").str()=="42","single-payload match capture");
    check(interpret(m,"outer",{Value::blob(Type::text(),"outer")}).str()=="42","branch local shadows outer type");
    check(m.function("capture").inferred_effects==effect_identity &&
        interpret(m,"capture",{integer("42")}).str()=="42","match arm propagates callback effect");
}

void local_callee_inputs() {
    auto m=compile(R"LANG(function choose[T](value: T, fallback: T) -> Bool:
    return value == fallback
function answer() -> Bool:
    val fallback = () => Some(42)
    val make = x => choose(x, fallback())
    return make(None)
function direct() -> Bool:
    val check_value = (v: Option[Int]) => v == None
    val build = x => check_value(x)
    return build(None)
function captured() -> Bool:
    val seed: UInt[8] = 42
    val read = () => Some(seed)
    val alias = read
    val build = x => choose(x, alias())
    return build(None)
function nested() -> Bool:
    val accept = (v: Option[Option[Int]]) => v == Some(None)
    val build = x => accept(Some(x))
    return build(None)
function typed(f: (Option[Int]) -> Bool effects []) -> Bool:
    val build = x => f(x)
    return build(None)
function passed() -> Bool:
    return typed(v => v == None)
function parameter() -> Bool:
    val test = (x, f: (Option[Int]) -> Bool effects []) => f(x)
    return test(None, v => v == None)
function shadowed() -> Bool:
    val Some = (arg: Option[Bool]) => arg == None
    val make = x => Some(x)
    return make(None)
function relay() -> Bool:
    val make = x => choose(x, Some(42))
    val id = y => y
    return make(id(None))
function aliased() -> Bool:
    val make = x => choose(x, Some(42))
    val copy = make
    val id = y => y
    return copy(id(None))
)LANG");
    for (const auto& fn:{"answer","captured","relay","aliased"})
        check(interpret(m,fn).str()=="false",std::string("closure argument inference for ")+fn);
    for (const auto& fn:{"direct","nested","passed","parameter","shadowed"})
        check(interpret(m,fn).str()=="true",std::string("closure parameter inference for ")+fn);
    rejects("E_INFER",[]{compile(R"LANG(function check_value(v: Option[Int]) -> Bool:
    return true
function bad() -> Bool:
    val check_value = 42
    val build = x => check_value(x)
    return build(None)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function test(v: Option[Int]) -> Bool:
    return true
function bad() -> Bool:
    val make = (x, test) => test(x)
    return make(None, 42)
)LANG");});
    rejects("E_EFFECT",[]{compile(R"LANG(function observed() -> Option[Int]:
    effects [io]
    ignore console.write_line("fallback")
    return Some(42)
function same_choice[T](value: T, fallback: T) -> Bool:
    return value == fallback
function infer_choice() -> Bool:
    effects []
    val fallback = () => observed()
    val make = x => same_choice(x, fallback())
    return make(None)
)LANG");});
    rejects("E_ARGUMENT",[]{compile(R"LANG(function bad() -> Bool:
    val check_value = (v: Option[Int]) => v == None
    val build = x => check_value(v = x)
    return build(None)
)LANG");});
}

void sibling_inputs() {
    auto m=compile(R"LANG(function choose[T](value: T, fallback: T) -> Bool:
    return value == fallback
function answer() -> Bool:
    val make = x => choose(x, Some(42))
    return make(None)
function named() -> Bool:
    val make = x => choose(fallback = Some(true), value = x)
    return make(None)
function unbound() -> Bool:
    val make = x => choose(x, Some(42))
    val answer = make(None)
    return not answer
function captured() -> Bool:
    val fallback: Option[UInt[8]] = Some(42)
    val make = x => choose(x, fallback)
    return make(None)
function twice() -> Bool:
    val make = (x, y) => choose(x, y)
    return make(None, Some(42))
function nested() -> Bool:
    val make = x => choose(Some(x), Some(Some(42)))
    return make(None)
function list_value() -> Bool:
    val make = x => choose(x, [42])
    return make([])
function same[T](a: T, b: T, c: T) -> Bool:
    return a == b and a == c
function typed_width() -> Bool:
    val fallback: Option[UInt[8]] = Some(42)
    val make = x => same(x, Some(42), fallback)
    return make(None)
function ignored() -> Int:
    val make = x => choose(x, Some(42))
    ignore make(None)
    return 42
)LANG");
    for (const auto& fn:{"answer","named","captured","twice","nested","list_value","typed_width"})
        check(interpret(m,fn).str()=="false",std::string("sibling inference for ")+fn);
    check(interpret(m,"unbound").str()=="true","sibling inference through saved result");
    check(interpret(m,"ignored").str()=="42","independent argument without result context");
    rejects("E_INFER",[]{compile(R"LANG(function choose[T](value: T, fallback: T) -> Bool:
    return true
function answer() -> Bool:
    val x: Option[Int] = Some(42)
    val make = x => choose(x, x)
    return make(None)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function choose[T](value: T, fallback: T) -> Bool:
    return true
function answer() -> Bool:
    val x: Option[Int] = Some(42)
    val make = x => choose(x, Some(x))
    return make(None)
)LANG");});
    rejects("E_MUTABILITY",[]{compile(R"LANG(function choose[T](value: T, fallback: T) -> Bool:
    return value == fallback
function tick(inout count: Int) -> Option[Int]:
    count += 1
    return Some(count)
function counted() -> (Bool, Int):
    var count = 0
    val build = x => choose(x, tick(inout count))
    return (build(None), count)
)LANG");});
}

void returned_function_inputs() {
    auto m=compile(R"LANG(function wrap[T](x: T) -> Option[T]:
    return Some(x)
function answer() -> Option[Option[Int]]:
    val make = x => wrap(x)
    return make(None)
function make(value: Option[Int]) -> Option[Option[Int]]:
    return Some(value)
function concrete() -> Option[Option[Int]]:
    val wrap = x => make(x)
    return wrap(None)
function pair[A, B](left: A, right: B) -> (A, B):
    return (left, right)
function named() -> (Option[Int], Option[Bool]):
    val build = (x, y) => pair(right = x, left = y)
    return build(None, None)
function layered() -> Option[Option[Option[Int]]]:
    val build = x => wrap(wrap(x))
    val alias = build
    val saved = None |> alias
    return saved
function head[T](items: List[T]) -> T:
    return items[0]
function composed() -> Option[Bool]:
    val first = x => head(x)
    val build = y => [y]
    return first(build(None))
function explicit() -> Option[UInt[8]]:
    val build = x => wrap::[UInt[8]](x)
    return build(42)
function tick(inout count: Int) -> Int:
    count += 1
    return 42
function once() -> (Option[Int], Int):
    var count = 0
    val build = x => wrap(x)
    return (build(tick(inout count)), count)
)LANG");
    for (const auto& [fn,expected]:std::vector<std::pair<std::string,std::string>>{
        {"answer","Option[Option[Int]].Some(value = Option[Int].None)"},
        {"concrete","Option[Option[Int]].Some(value = Option[Int].None)"},
        {"named","(Option[Int].None, Option[Bool].None)"},
        {"layered","Option[Option[Option[Int]]].Some(value = Option[Option[Int]].Some(value = Option[Int].None))"},
        {"composed","Option[Bool].None"},
        {"explicit","Option[UInt[8]].Some(value = 42)"},
        {"once","(Option[Int].Some(value = 42), 1)"}
    }) check(interpret(m,fn).str()==expected,"returned function context for "+fn);
    rejects("E_INFER",[]{compile(R"LANG(function unused[T](x: T) -> Int:
    return 42
function bad() -> Int:
    val build = x => unused(x)
    return build(None)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function wrap[T](x: T) -> Option[T]:
    return Some(x)
function answer() -> Option[Option[Int]]:
    val make = x => wrap::[Option[Bool]](x)
    return make(None)
)LANG");});
    rejects("E_EFFECT",[]{compile(R"LANG(function logged[T](value: T) -> Option[T]:
    effects [io]
    ignore console.write_line("event")
    return Some(value)
function bad() -> Option[Option[Int]]:
    effects []
    val build = x => logged(x)
    return build(None)
)LANG");});
}

void checked_constructor_inputs() {
    auto m=compile(R"LANG(struct Box[T]:
    value: T
function answer() -> Result[Box[Option[Int]], ConstructionError]:
    val make = x => Box.try_create(x)
    return make(None)
struct Window[T]:
    start: Int
    end: Int
    payload: T
    invariant start <= end
function invalid() -> Result[Window[Option[Int]], ConstructionError]:
    val build = x => Window.try_create(end = 1, start = 2, payload = x)
    return build(None)
function explicit() -> Result[Box[Option[Bool]], ConstructionError]:
    val make = x => Box::[Option[Bool]].try_create(x)
    return None |> make
function tick(inout count: Int) -> Int:
    count += 1
    return 42
function once() -> (Result[Box[Int], ConstructionError], Int):
    var calls = 0
    val wrap = x => Box.try_create(x)
    return (wrap(tick(inout calls)), calls)
)LANG");
    check(interpret(m,"answer").str()==
        "Result[Box[Option[Int]], ConstructionError].Ok(value = Box[Option[Int]](value = Option[Int].None))",
        "checked constructor inference for answer");
    check(interpret(m,"explicit").str()==
        "Result[Box[Option[Bool]], ConstructionError].Ok(value = Box[Option[Bool]](value = Option[Bool].None))",
        "checked constructor inference for explicit");
    check(interpret(m,"invalid").str()==
        "Result[Window[Option[Int]], ConstructionError].Err(error = ConstructionError.InvariantViolation)",
        "checked constructor inference for invalid");
    check(interpret(m,"once").str()==
        "(Result[Box[Int], ConstructionError].Ok(value = Box[Int](value = 42)), 1)",
        "checked constructor inference for once");
    rejects("E_INFER",[]{compile(R"LANG(struct Box[T]:
    value: T
function answer() -> Result[Box[Option[Int]], Bool]:
    val make = x => Box.try_create(x)
    return make(None)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(struct Other[T]:
    value: T
struct Box[T]:
    value: T
function answer() -> Result[Other[Option[Int]], ConstructionError]:
    val make = x => Box.try_create(x)
    return make(None)
)LANG");});
    rejects("E_MUST_USE",[]{compile(R"LANG(struct Box[T]:
    value: T
function bad():
    val make = x => Box.try_create(x)
    val saved: Result[Box[Option[Int]], ConstructionError] = make(None)
)LANG");});
}

void returned_constructor_inputs() {
    auto m=compile(R"LANG(struct Pair[A, B]:
    left: A
    right: B
enum Reading[T]:
    Sample(value: T)
    Empty
function nested() -> Option[Option[Int]]:
    val wrap = x => Some(x)
    return wrap(None)
function ok() -> Result[Int, Bool]:
    val wrap = x => Ok(x)
    return wrap(42)
function typed() -> Result[Int, Bool]:
    val wrap = (x: Int) => Ok(x)
    return wrap(42)
function named() -> Pair[Option[Int], Option[Bool]]:
    val create = (b, a) => Pair(right = b, left = a)
    return create(None, None)
function layered() -> Reading[Option[Option[Int]]]:
    val make = x => Sample(Some(x))
    return make(None)
function composed() -> Result[Option[Bool], Text]:
    val id = x => x
    val build = x => Ok(x)
    return build(id(None))
function saved() -> Result[Option[Bool], Int]:
    val build = x => Ok(x)
    val alias = build
    val result = None |> alias
    return result
function answer() -> Int:
    val inc = x => x + 1
    val later = (n: Int) => n + 1
    return inc(later(40))
function tick(inout count: Int) -> Int:
    count += 1
    return 42
function once() -> (Result[Int, Bool], Int):
    var calls = 0
    val wrap = x => Ok(x)
    return (wrap(tick(inout calls)), calls)
function wrapped() -> Result[Option[Int], Bool]:
    val wrap = x => Ok(Some(x))
    return wrap(42)
function explicit() -> Option[Option[Bool]]:
    val wrap = x => Option::[Option[Bool]].Some(x)
    return wrap(None)
function choose() -> Option[Int]:
    val inc = x => Some(x + 1)
    return inc(41)
function bound() -> Result[Int, Bool]:
    val wrap = x => Ok(x)
    val send: (Int) -> Result[Int, Bool] effects [] = wrap
    return send(42)
function apply(f: (Int) -> Result[Int, Bool] effects []) -> Result[Int, Bool]:
    return f(42)
function passed() -> Result[Int, Bool]:
    val wrap = x => Ok(x)
    return apply(wrap)
)LANG");
    for (const auto& [fn,expected]:std::vector<std::pair<std::string,std::string>>{
        {"nested","Option[Option[Int]].Some(value = Option[Int].None)"},
        {"ok","Result[Int, Bool].Ok(value = 42)"},
        {"bound","Result[Int, Bool].Ok(value = 42)"},
        {"passed","Result[Int, Bool].Ok(value = 42)"},
        {"typed","Result[Int, Bool].Ok(value = 42)"},
        {"named","Pair[Option[Int], Option[Bool]](left = Option[Int].None, right = Option[Bool].None)"},
        {"layered","Reading[Option[Option[Int]]].Sample(value = Option[Option[Int]].Some(value = Option[Int].None))"},
        {"composed","Result[Option[Bool], Text].Ok(value = Option[Bool].None)"},
        {"saved","Result[Option[Bool], Int].Ok(value = Option[Bool].None)"},
        {"answer","42"},
        {"once","(Result[Int, Bool].Ok(value = 42), 1)"},
        {"wrapped","Result[Option[Int], Bool].Ok(value = Option[Int].Some(value = 42))"},
        {"explicit","Option[Option[Bool]].Some(value = Option[Bool].None)"},
        {"choose","Option[Int].Some(value = 42)"}
    }) check(interpret(m,fn).str()==expected,"returned constructor context for "+fn);
    rejects("E_TYPE",[]{compile(R"LANG(function bad() -> Option[Option[Int]]:
    val Some = (arg: Bool) => Option.Some(Option.Some(42))
    val wrap = x => Some(x)
    return wrap(None)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(struct Point:
    x: Option[Int]
struct Other:
    x: Option[Int]
function bad() -> Other:
    val create = x => Point(x)
    return create(None)
)LANG");});
    rejects("E_MUST_USE",[]{compile(R"LANG(function bad():
    val wrap = x => Ok(x)
    val saved: Result[Int, Bool] = wrap(42)
)LANG");});
    rejects("E_MUST_USE",[]{compile(R"LANG(function bad(status: Result[Int, Bool]) -> Option[(Result[Int, Bool], Option[Bool])]:
    val wrap = x => Some((status, x))
    return wrap(None)
)LANG");});
    rejects("E_EFFECT",[]{compile(R"LANG(function logged(n: Int) -> Int:
    effects [io]
    ignore console.write_line("event")
    return n
function bad() -> Result[Int, Bool]:
    effects []
    val wrap = x => Ok(logged(x))
    return wrap(42)
)LANG");});
}

void returned_collection_inputs() {
    auto m=compile(R"LANG(function wrap[T](x: T) -> T:
    return x
function listed() -> List[Option[Int]]:
    val collect = (a, b) => [b, a]
    return wrap(collect(None, Some(42)))
function fixed() -> Array[Option[Bool], 2]:
    val collect = (a, b) => Array(b, a)
    return collect(None, Some(true))
function mixed() -> (List[Option[Int]], Array[Option[Text], 2]):
    val pack = (a, b) => ([a, a], Array(b, b))
    val saved = pack(None, None)
    return saved
function nested() -> List[(Option[Bool], Option[Int])]:
    val id = x => x
    val pairs = (a, b) => [(b, a)]
    return pairs(id(None), None)
function records() -> List[record(a: Option[Text], b: Option[Bool])]:
    val rows = (x, y) => [record(b = y, a = x)]
    return None |> rows(None, it)
)LANG");
    for (const auto& [fn,expected]:std::vector<std::pair<std::string,std::string>>{
        {"listed","[Option[Int].Some(value = 42), Option[Int].None]"},
        {"fixed","Array[Option[Bool], 2](Option[Bool].Some(value = true), Option[Bool].None)"},
        {"mixed","([Option[Int].None, Option[Int].None], Array[Option[Text], 2](Option[Text].None, Option[Text].None))"},
        {"nested","[(Option[Bool].None, Option[Int].None)]"},
        {"records","[record(a = Option[Text].None, b = Option[Bool].None)]"}
    }) check(interpret(m,fn).str()==expected,"returned collection context for "+fn);
    rejects("E_INFER",[]{compile(R"LANG(function bad() -> (List[Option[Int]], Array[Option[Bool], 1]):
    val pack = x => ([x], Array(x))
    return pack(None)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function bad() -> Array[Option[Int], 3]:
    val pack = (x, y) => Array(y, x)
    return pack(None, None)
)LANG");});
    rejects("E_MUST_USE",[]{compile(R"LANG(function bad():
    val pack = x => [x]
    val saved: List[Result[Int, Bool]] = pack(Ok(42))
)LANG");});
    rejects("E_COPY",[]{compile(R"LANG(@noncopyable
struct Token:
    id: Int
function bad() -> List[Option[Token]]:
    val pack = x => [x, x]
    return pack(None)
)LANG");});

    // A single enclosing generic call supplies all parameter types.
    std::string params,values,types,args;
    for (int i=0;i<512;++i) {
        if (i) {params+=", ";values+=", ";types+=", ";args+=", ";}
        params+="x"+std::to_string(i);
        values+="x"+std::to_string(511-i);
        types+=i%2?"Option[Int]":"Option[Bool]";
        args+="None";
    }
    compile("function wrap[T](x: T) -> T:\n    return x\nfunction wide() -> ("+types+
            "):\n    val pack = ("+params+") => ("+values+")\n    return wrap(pack("+args+"))\n");
}

void returned_product_inputs() {
    auto m=compile(R"LANG(function swapped() -> (Option[Int], Option[Bool]):
    val pair = (a, b) => (b, a)
    return pair(None, None)
function deep() -> (Option[Int], (Bool, Option[Text])):
    val pack = (a, b) => (b, (true, a))
    val copy = pack
    val saved = None |> copy(it, None)
    return saved
function duplicate() -> (Option[Int], Option[Int]):
    val twice = x => (x, x)
    return twice(None)
function fields() -> record(a: Option[Int], z: (Option[Bool], Int)):
    val pair = (a, b) => record(z = (b, 42), a = a)
    return pair(None, None)
function nested() -> (Option[Text], Option[Int]):
    val id = x => x
    val swap = (a, b) => (b, a)
    return swap(id(None), None)
function mixed() -> (Bool, Option[Int]):
    val pack = (a, b) => (a > 0, b)
    return pack(1, None)
function result_pair() -> (Result[Int, Bool], Result[Text, Int]):
    val swap = (a, b) => (b, a)
    return swap(Err(1), Ok(42))
function width() -> (UInt[8], UInt[16]):
    val swap = (a, b) => (b, a)
    return swap(2, 1)
function main() -> (Option[Int], Option[Bool]):
    val id = x => x
    val swap = (a, b) => (b, a)
    val left = id(None)
    val right = swap(left, None)
    return right
)LANG");
    for (const auto& [fn,expected]:std::vector<std::pair<std::string,std::string>>{
        {"swapped","(Option[Int].None, Option[Bool].None)"},
        {"deep","(Option[Int].None, (true, Option[Text].None))"},
        {"duplicate","(Option[Int].None, Option[Int].None)"},
        {"fields","record(a = Option[Int].None, z = (Option[Bool].None, 42))"},
        {"nested","(Option[Text].None, Option[Int].None)"},
        {"mixed","(true, Option[Int].None)"},
        {"result_pair","(Result[Int, Bool].Ok(value = 42), Result[Text, Int].Err(error = 1))"},
        {"width","(1, 2)"},
        {"main","(Option[Int].None, Option[Bool].None)"}
    }) check(interpret(m,fn).str()==expected,"returned product context for "+fn);
    rejects("E_INFER",[]{compile(R"LANG(function bad() -> (Option[Int], Option[Bool]):
    val duplicate = x => (x, x)
    return duplicate(None)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function bad() -> (Option[Int], Bool):
    val captured = Some(42)
    val pair = (a, b) => (captured, b)
    return pair(None, true)
)LANG");});
    rejects("E_TYPE",[]{compile(R"LANG(function bad() -> (Option[Int], Bool):
    val pair = (a, b) => (Some(a), b)
    return pair(None, true)
)LANG");});
}

void returned_parameter_inputs() {
    auto m=compile(R"LANG(function ok() -> Result[Int, Bool]:
    val id = x => x
    return id(Ok(42))
function error_path() -> Result[Int, Bool]:
    val second = (a, b) => b
    return Err(false) |> second("unused", it)
function none() -> Option[Int]:
    val id = x => x
    return id(None)
function alias() -> Result[Int, Bool]:
    val id = x => x
    val copy = id
    val res = Ok(42) |> copy
    val other = res
    return other
function nested() -> (Option[UInt[8]], Int):
    val id = x => x
    return (id(id(Some(42))), 1)
function assign() -> Option[Int]:
    val id = x => x
    var value = Some(42)
    value = id(None)
    return value
function peer() -> Option[Int]:
    val id = x => x
    val xs = [id(None), Some(42)]
    return xs[0]
function earlier() -> Option[Int]:
    val id = x => x
    val next = y => y
    return next(id(None))
function wrap[T](value: T) -> T:
    return value
function adapter() -> Result[Int, Bool]:
    val id = x => x
    return wrap(id(Ok(42)))
function match_case(flag: Bool) -> Option[Int]:
    val id = x => x
    val item = match flag:
        case true:
            id(None)
        case false:
            Some(42)
    return item
function typed() -> Option[Int]:
    val id = x => x
    val item: Option[Int] = id(None)
    return item
function both() -> (Option[Int], Option[Int]):
    return (match_case(true), match_case(false))
function advance(inout calls: Int) -> Int:
    calls += 1
    return calls
function ordered() -> (Option[Int], Int):
    var calls = 0
    val second = (a, b) => b
    val item: Option[Int] = Some(advance(inout calls)) |> second(advance(inout calls), it)
    return (item, calls)
)LANG");
    for (auto fn:{"ok","alias","adapter"})
        check(interpret(m,fn).str()=="Result[Int, Bool].Ok(value = 42)","forward expected error type");
    for (auto fn:{"none","assign","peer","earlier","typed"})
        check(interpret(m,fn).str()=="Option[Int].None","nullary variant in context");
    check(interpret(m,"nested").str()=="(Option[UInt[8]].Some(value = 42), 1)","outer width through nested calls");
    check(interpret(m,"error_path").str()=="Result[Int, Bool].Err(error = false)","only second parameter is returned");
    check(interpret(m,"both").str()=="(Option[Int].None, Option[Int].Some(value = 42))","match peer provides context");
    check(interpret(m,"ordered").str()=="(Option[Int].Some(value = 1), 2)","pipe input still runs first");
    rejects("E_INFER",[]{compile(R"LANG(function bad() -> Option[Int]:
    val first = x => Some(42)
    return first(None)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function bad():
    val id = x => x
    val a: Option[Int] = id(None)
    val b: Option[Bool] = id(None)
    ignore (a, b)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function bad() -> Option[Int]:
    val second = (a, b) => b
    return second(None, Some(42))
)LANG");});
}

void variant_lambda_inputs() {
    auto m=compile(R"LANG(enum Reading[T]:
    Sample(value: T)
    Empty
    Pair(left: T, right: T)
enum TaskData[T]:
    Apply(op: (T) -> T effects [], seed: T)
function direct() -> Reading[Int]:
    val id = x => x
    return id(Sample(42))
function nested() -> Reading[Reading[Bool]]:
    val id = x => x
    return id(Reading.Sample(Sample(true)))
function named() -> Reading[UInt[8]]:
    val id = x => x
    val seed: UInt[8] = 42
    return id(Pair(right = 1, left = seed))
function explicit() -> Reading[UInt[8]]:
    val id = x => x
    return id(Reading::[UInt[8]].Sample(42))
function empty() -> Reading[Int]:
    val id = x => x
    return id(Reading::[Int].Empty)
function apply() -> Int:
    val inc = x => x + 1
    val work = Apply(seed = 41, op = inc)
    return match work:
        case Apply(run, value):
            run(value)
function answer() -> Option[Int]:
    val id = x => x
    return id(Some(42))
function none() -> Option[Int]:
    val id = x => x
    return id(Option::[Int].None)
function ok() -> Result[Int, Bool]:
    val id = x => x
    return id(Result::[Int, Bool].Ok(42))
)LANG");
    for (const auto& [fn,expected]:std::vector<std::pair<std::string,std::string>>{
        {"direct","Reading[Int].Sample(value = 42)"},
        {"nested","Reading[Reading[Bool]].Sample(value = Reading[Bool].Sample(value = true))"},
        {"named","Reading[UInt[8]].Pair(left = 42, right = 1)"},
        {"explicit","Reading[UInt[8]].Sample(value = 42)"},
        {"empty","Reading[Int].Empty"},
        {"apply","42"},
        {"answer","Option[Int].Some(value = 42)"},
        {"none","Option[Int].None"},
        {"ok","Result[Int, Bool].Ok(value = 42)"}
    }) check(interpret(m,fn).str()==expected,"variant evidence for "+fn);
    auto distinct=compile(R"LANG(enum Reading[T]:
    Sample(value: T)
enum Measure[T]:
    Sample(value: T)
function both() -> (Reading[Int], Measure[Bool]):
    val a = x => x
    val b = y => y
    return (a(Reading.Sample(42)), b(Measure.Sample(true)))
)LANG");
    check(interpret(distinct,"both").str()=="(Reading[Int].Sample(value = 42), Measure[Bool].Sample(value = true))",
        "qualified variants keep separate owners");
    const std::string variants=R"LANG(enum Reading[T]:
    Sample(value: T)
enum Measure[T]:
    Sample(value: T)
)LANG";
    auto contextual=compile(variants+R"LANG(function one() -> Reading[Int]:
    val id = x => x
    return id(Sample(42))
function two() -> Measure[Int]:
    val id = x => x
    return id(Sample(42))
)LANG");
    check(interpret(contextual,"one").str()=="Reading[Int].Sample(value = 42)" &&
          interpret(contextual,"two").str()=="Measure[Int].Sample(value = 42)",
          "the declared result selects the owner of the same short variant");
    rejects("E_INFER",[&]{compile(variants+R"LANG(function bad():
    val id = x => x
    ignore id(Sample(42))
)LANG");});
}

void constructor_lambda_inputs() {
    auto m=compile(R"LANG(struct Box[T]:
    value: T
struct Shift[T]:
    delta: T
    extra: T = delta
function tick(inout count: Int) -> Int:
    count += 1
    return 1
function once() -> (Int, Int):
    var count = 0
    val double = n => n * 2
    val Box(Shift(extra = b, delta = a)) = Box(Shift(tick(inout count)))
    val adjust = x => x + a + b
    return (double(adjust(19)), count)
function mixed() -> UInt[8]:
    val id = n => n
    val seed: UInt[8] = 42
    val Shift(a, b) = Shift(extra = 1, delta = seed)
    val choose = x => a
    return id(choose(0))
function direct() -> Box[Int]:
    val id = x => x
    return id(Box(42))
function explicit() -> UInt[8]:
    val id = n => n
    val Box(a) = Box::[UInt[8]](42)
    val choose = x => a
    return id(choose(0))
struct Apply[T]:
    op: (T) -> T effects []
    seed: T
function answer() -> Int:
    val inc = x => x + 1
    val Apply(run, value) = Apply(seed = 41, op = inc)
    return run(value)
)LANG");
    check(interpret(m,"once").str()=="(42, 1)","nested constructors reuse the earlier field for a default");
    check(interpret(m,"direct").str()=="Box[Int](value = 42)","direct constructor evidence has the specialized result");
    for (auto name:{"mixed","explicit","answer"})
        check(interpret(m,name).str()=="42","typed fields, explicit arguments and callback inputs");
    rejects("E_ARGUMENT",[]{compile(R"LANG(struct Box[T]:
    value: T
function bad() -> Int:
    val id = x => x
    val Box(n) = Box(42, 0)
    val choose = y => n
    return id(choose(0))
)LANG");});
}

void struct_binding_inputs() {
    auto m=compile(R"LANG(struct Adjustment:
    delta: Int
    unused: Bool
    pair: (Text, Int)
function adjustments(inout calls: Int) -> Adjustment:
    calls += 1
    return Adjustment(3, false, ("ok", 2))
function projected() -> ((Text, Int), Int):
    var calls = 0
    val id = n => n
    val Adjustment(pair = (name, shift), delta = offset, *_) = adjustments(inout calls)
    val adjust = x => (name, x - shift + offset)
    return (id(adjust(41)), calls)
function direct() -> (Bool, Int):
    val pair = (a, b) => (a, b)
    val Adjustment(delta, flag, _) = Adjustment(42, true, ("", 1))
    return pair(flag, delta)
)LANG");
    check(interpret(m,"projected").str()=="((\"ok\", 42), 1)","named fields and nested captures evaluate once");
    check(interpret(m,"direct").str()=="(true, 42)","positional fields provide direct argument types");
    rejects("E_MUST_USE",[]{compile(R"LANG(struct Pending:
    value: Int
    status: Result[Int, Bool]
function bad(input: Pending) -> Int:
    val double = n => n * 2
    val Pending(value, *_) = input
    val inc = x => x + value
    return double(inc(20))
)LANG");});
}

void tuple_binding_inputs() {
    auto m=compile(R"LANG(function produce(inout calls: Int) -> (Int, (Bool, Int)):
    calls += 1
    return (3, (true, 2))
function once() -> (Int, Int):
    var calls = 0
    val double = n => n * 2
    val (delta, (_, shift)) = produce(inout calls)
    val adjust = x => x - shift + delta
    return (double(adjust(20)), calls)
function mixed() -> (Text, Int):
    val id = n => n
    val (name, (offset, _)) = ("answer", (1, false))
    val inc = x => (name, x + offset)
    return id(inc(41))
function writes() -> Int:
    val double = n => n * 2
    var (first, last) = (0, 3)
    first += 4
    val inc = x => x + first - last
    first = 0
    last = 0
    return 20 |> inc |> double
function selected(flag: Bool) -> Int:
    val double = n => n * 2
    val (offset, extra) = match flag:
        case true:
            (2, 1)
        case false:
            (5, 3)
    val inc = x => x + offset - extra
    return double(inc(20))
function both() -> (Int, Int):
    return (selected(true), selected(false))
function direct() -> (Bool, Int):
    val pair = (a, b) => (a, b)
    val (offset, flag) = (42, true)
    return pair(flag, offset)
function alias() -> Int:
    val double = n => n * 2
    val (offset, _) = (1, true)
    val step = offset
    val inc = x => x + step
    return double(inc(20))
)LANG");
    for (auto name:{"writes","alias"})
        check(interpret(m,name).str()=="42","tuple leaves preserve aliases and capture time");
    check(interpret(m,"once").str()=="(42, 1)","nested tuple initializer runs once");
    check(interpret(m,"mixed").str()=="(\"answer\", 42)","distinct captured field types");
    check(interpret(m,"direct").str()=="(true, 42)","direct call uses projected inputs in argument order");
    check(interpret(m,"both").str()=="(42, 44)","tuple capture from a match result");
    for (const auto& [code,line]:std::vector<std::pair<std::string,std::string>>{
        {"E_NAME","val (offset, offset) = (1, 2)"},
        {"E_MUTABILITY","val (offset, _) = (1, 2)\n    offset += 1"},
        {"E_MUST_USE","val (offset, _) = (1, token)"}
    }) rejects(code,[&]{compile("function bad(token: Result[Int, Bool]) -> Int:\n"
        "    val double = n => n * 2\n    "+line+
        "\n    val inc = x => x + offset\n    return double(inc(20))\n");});
}

void match_binding_inputs() {
    auto m=compile(R"LANG(function bump(inout calls: Int) -> Int:
    calls += 1
    return calls
function answer(flag: Bool) -> (Int, Int):
    var calls = 0
    val double = n => n * 2
    val offset = match flag:
        case true:
            bump(inout calls)
        case false:
            2
    val inc = x => x + offset
    return (double(inc(20)), calls)
function both() -> ((Int, Int), (Int, Int)):
    return (answer(true), answer(false))
function writes() -> Int:
    val double = n => n * 2
    var offset = match true:
        case true:
            0
        case false:
            2
    offset += 1
    val inc = x => x + offset
    offset = 10
    return 20 |> inc |> double
function nested() -> Int:
    val double = n => n * 2
    val offset = match true:
        case true:
            match false:
                case true:
                    2
                case false:
                    val offset = 1
                    offset
        case false:
            3
    val delta = offset
    val inc = x => x + delta
    return double(inc(20))
function direct() -> Int:
    val id = x => x
    val value = match false:
        case true:
            1
        case false:
            42
    return id(value)
function typed() -> Int:
    val double = n => n * 2
    val offset: Int = match 1:
        case val offset:
            offset
    val inc = x => x + offset
    return double(inc(20))
function passthrough(n: Int) -> Int:
    val double = x => x * 2
    val offset = match n:
        case val v:
            v
    val inc = x => x + offset
    return double(inc(20))
function result() -> Int:
    return passthrough(1)
function optional(n: Option[Int]) -> Int:
    val double = x => x * 2
    val offset = match n:
        case Some(val value):
            value
        case None:
            return 0
    val inc = x => x + offset
    return double(inc(20))
function payload() -> Int:
    return optional(Some(1))
function shadow() -> Int:
    val double = x => x * 2
    val offset = match 1:
        case val offset:
            offset
    val inc = x => x + offset
    return double(inc(20))
function inner() -> Int:
    val double = x => x * 2
    val offset = match true:
        case true:
            val local = v => v + 1
            local(0)
        case false:
            2
    val inc = x => x + offset
    return double(inc(20))
)LANG");
    for (auto name:{"writes","nested","direct","typed","result","payload","shadow","inner"})
        check(interpret(m,name).str()=="42","match result is distinct from subject and arm bindings");
    check(interpret(m,"both").str()=="((42, 1), (44, 0))","only the selected match arm runs");
    for (auto arms:{"            []\n        case false:\n            []\n",
                    "            1\n        case false:\n            false\n"}) {
        rejects("E_INFER",[&]{compile(std::string("function bad():\n    val id = x => x\n"
            "    val token = match true:\n        case true:\n")+arms+
            "    val use = y => token\n    ignore id(use(1))\n");});
    }
}

void assignment_sequence_inputs() {
    auto m=compile(R"LANG(function bump(inout calls: Int) -> Int:
    calls += 1
    return calls
function answer() -> Int:
    val double = n => n * 2
    var offset = 0
    offset += 1
    val inc = x => x + offset
    offset += 100
    return double(inc(20))
function once() -> (Int, Int):
    var calls = 0
    val double = n => n * 2
    var offset = 0
    offset = bump(inout calls)
    val inc = x => x + offset
    offset = 0
    return (double(inc(20)), calls)
function indexed() -> Int:
    val double = n => n * 2
    var offsets = Array(0, 0)
    offsets[1] += 1
    val inc = x => x + offsets[1]
    offsets[1] = 9
    return 20 |> inc |> double
function nested() -> Int:
    val double = n => n * 2
    var offset = 0
    for i in range(2):
        if i == 0:
            val offset = false
            assert not offset
        else:
            offset += i
    val inc = x => x + offset
    return double(inc(20))
function choose(flag: Bool) -> Int:
    val double = n => n * 2
    var offset = 0
    offset = match flag:
        case true:
            1
        case false:
            2
    val inc = x => x + offset
    return double(inc(20))
function earlier() -> Int:
    var offset = 0
    val double = n => n * 2
    while offset < 1:
        offset += 1
    val inc = x => x + offset
    return double(inc(20))
function both() -> (Int, Int):
    return (choose(true), choose(false))
)LANG");
    for (auto name:{"answer","indexed","nested","earlier"})
        check(interpret(m,name).str()=="42","capture observes preceding writes and ignores later ones");
    check(interpret(m,"once").str()=="(42, 1)","assignment RHS executes once");
    check(interpret(m,"both").str()=="(42, 44)","match writes follow runtime control flow");
    for (const auto& [code,line]:std::vector<std::pair<std::string,std::string>>{
        {"E_MUTABILITY","val offset = 0\n    offset += 1"},
        {"E_TYPE","var offset = 0\n    offset = false"},
        {"E_NAME","var offset = 0\n    missing = 1"}
    }) rejects(code,[&]{compile("function bad() -> Int:\n    val double = n => n * 2\n    "+line+
        "\n    val inc = x => x + offset\n    return double(inc(20))\n");});
}

void intervening_lambda_inputs() {
    auto m=compile(R"LANG(function produce(inout calls: Int) -> Int:
    calls += 1
    return calls
function answer() -> Int:
    val double = n => n * 2
    val offset = 1
    val inc = x => x + offset
    return double(inc(20))
function once() -> (Int, Int):
    var calls = 0
    val double = n => n * 2
    val offset = produce(inout calls)
    val inc = x => x + offset + offset
    return (double(inc(19)), calls)
function mix() -> Int:
    val outer = 1
    val double = n => n * 2
    val seed = 18
    var offset: Int = 1
    val delta = offset
    val inc = x => x + offset + outer + delta
    offset = 4
    return seed |> inc |> double
function nested() -> Int:
    val double = n => n * 2
    val first = 2
    val adjust = n => n + first
    var extra = 1
    val inc = x => Shared(x + extra).get()
    extra = 3
    return double(adjust(inc(18)))
function unused() -> Int:
    val double = n => n * 2
    val untouched = 0
    val inc = x => x + 1
    return double(inc(20))
function alias() -> Int:
    val double = n => n * 2
    val offset = 1
    val inc = x => x + offset
    val plus = inc
    return double(plus(20))
function parameter() -> Int:
    val double = n => n * 2
    val offset = false
    val inc = offset => offset + 1
    return double(inc(20))
function escaped() -> (Int) -> Int effects []:
    val id = n => n
    var offset = 1
    val inc = x => x + offset
    offset = 10
    ignore id(inc(20))
    return inc
function later() -> Int:
    val call = escaped()
    return call(41)
)LANG");
    for (auto name:{"answer","mix","nested","unused","alias","parameter","later"})
        check(interpret(m,name).str()=="42","reverse inference preserves intervening locals and captures");
    check(interpret(m,"once").str()=="(42, 1)","capture inference never executes a producer");
    check(m.function("nested").inferred_effects==effect_identity,"prepared captures preserve effects");
    rejects("E_MUST_USE",[]{compile(R"LANG(function bad() -> Int:
    val id = n => n
    val token: Result[Int, Bool] = Ok(42)
    val read = x => token.is_ok()
    ignore id(read(0))
    return 42
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function bad():
    val f = x => x
    val token = f
    val g = y => token(y)
    ignore f(g(42))
)LANG");});
}

void reverse_lambda_inputs() {
    auto m=compile(R"LANG(function answer() -> Int:
    val double = n => n * 2
    val inc = x => x + 1
    return double(inc(20))
function piped() -> Int:
    val double = n => n * 2
    val inc = x => x + 1
    val alias = inc
    return 20 |> alias |> double
function nested() -> Int:
    val scaled = x => x + 2
    val double = n => n * 2
    val inc = x => x + 1
    return scaled(double(inc(19)))
function before() -> Int:
    val double = n => n * 2
    val inc = (x: Int) => x + 1
    return double(inc(20))
function snapshot() -> Int:
    var offset = 1
    val double = n => n * 2
    val inc = x => Shared(x + offset).get()
    offset = 3
    return double(inc(20))
function shadow() -> Int:
    val double = n => n * 2
    val inc = x => x + 1
    val alias = inc
    if true:
        val inc = (v: Bool) => v
        assert inc(true)
        return double(alias(20))
    return 0
function cached() -> Int:
    val double = n => n * 2
    val inc = x => x + 1
    val item = inc(20)
    val rows = match true:
        case true:
            item
        case false:
            1
    return double(item)
function pair() -> Int:
    val sum = (a, b) => a + b
    val inc = x => x + 1
    val dec = x => x - 1
    return sum(inc(20), dec(22))
)LANG");
    for (auto name:{"answer","piped","nested","before","snapshot","shadow","cached","pair"})
        check(interpret(m,name).str()=="42","reverse composition preserves input and capture order");
    check(m.function("snapshot").inferred_effects==effect_identity,"prepared lambda retains its effects");
    rejects("E_INFER",[]{compile(R"LANG(function bad():
    val f = x => x
    val g = y => y
    ignore f(g([]))
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function bad():
    val f = x => x
    val g = y => f(y)
    ignore f(g(42))
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function bad():
    val f = x => x
    val g = y => y
    ignore f(g(f))
)LANG");});
}

void composed_lambda_inputs() {
    auto m=compile(R"LANG(function identity[T](x: T) -> T:
    return x
function answer() -> Int:
    val inc = x => x + 1
    val double = n => n * 2
    return double(inc(20))
function piped() -> Int:
    val inc = x => x + 1
    val double = n => n * 2
    val alias = inc
    val later = alias
    return 20 |> later |> double
function nested() -> Int:
    val inc = x => x + 1
    val double = n => n * 2
    val scaled = x => x + 2
    return scaled(identity(double(inc(19))))
function before() -> Int:
    val inc = (x: Int) => x + 1
    val double = n => n * 2
    return double(inc(20))
function snapshot() -> Int:
    var offset = 1
    val inc = x => Shared(x + offset).get()
    offset = 3
    val double = n => n * 2
    return double(inc(20))
function shadow() -> Int:
    val inc = x => x + 1
    val double = n => n * 2
    val alias = inc
    if true:
        val inc = (v: Bool) => v
        assert inc(true)
        return double(alias(20))
    return 0
function cached() -> Int:
    val inc = x => x + 1
    val double = n => n * 2
    val item = inc(20)
    val rows = match true:
        case true:
            item
        case false:
            1
    return double(item)
function from_parameter(f: (Int) -> Int effects []) -> Int:
    val double = n => n * 2
    return double(f(20))
function parameter() -> Int:
    val inc = (x: Int) => x + 1
    return from_parameter(inc)
function types() -> Bool:
    val inc = x => x + 1
    val take_both = (v, f) => f(v) == 42
    val alias = inc
    return take_both(alias(40), alias)
)LANG");
    for (auto name:{"answer","piped","nested","before","snapshot","shadow","cached","parameter"})
        check(interpret(m,name).str()=="42","checked callable result reaches the consumer");
    check(interpret(m,"types").str()=="true","the alias itself and its result have different types");
    check(m.function("snapshot").inferred_effects==effect_identity,"composition retains effects");
    rejects("E_INFER",[]{compile(R"LANG(function bad():
    val f = x => x
    ignore f(f(true, false))
)LANG");});
    rejects("E_TYPE",[]{compile(R"LANG(function bad():
    val inc = x => x + 1
    val id = n => n
    ignore id(inc(20))
    ignore id(false)
)LANG");});
}

void producer_lambda_inputs() {
    auto source=std::string(R"LANG(function identity[T](value: T) -> T:
    return value
function wrap[T](value: T) -> List[T]:
    return [value]
function make(inout calls: Int) -> List[Int]:
    calls += 1
    return [42]
function once() -> (List[Int], Int):
    val id = x => x
    var calls = 0
    val copy = id
    val selected = copy(make(inout calls))
    return (selected, calls)
function direct() -> List[Int]:
    val id = x => x
    return id(identity(wrap(value = 42)))
function pipe() -> List[Int]:
    val id = x => x
    return 42 |> wrap |> identity |> id
function later() -> List[Int]:
    val id = x => x
    val n = 42
    val items = wrap(n)
    val a = items
    return id(a)
function pairs() -> (List[Int], Bool):
    val pair = (a, b) => (a, b)
    return pair([42], identity(true))
function local(n: Int) -> List[Int]:
    val first = x => x
    ignore first(true)
    val a = wrap(n)
    if true:
        val n = false
        val id = x => x
        val alias = identity(a)
        return id(alias)
    return []
function narrow(n: UInt[8]) -> List[UInt[8]]:
    val id = x => x
    ignore id([1])
    val typed: List[UInt[8]] = [n]
    return id(typed)
)LANG");
    auto m=compile(source);
    for (auto name:{"direct","later","pipe"})
        check(interpret(m,name).str()=="[42]","direct input follows nested calls, pipelines and aliases");
    check(interpret(m,"once").str()=="([42], 1)","argument inference never runs the producer");
    check(interpret(m,"pairs").str()=="([42], true)","independent parameter hints");
    check(interpret(m,"local",{integer("42")}).str()=="[42]","earlier initializer keeps its original local");
    check(interpret(m,"narrow",{Value::integer(Type::natural(8),llvm::APInt(8,42))}).str()=="[42]",
        "typed use constrains earlier list literals");
    for (auto expr:{"identity([])","identity(id)","[id]"})
        rejects("E_INFER",[&]{compile(source+"function bad():\n    val id = x => x\n    ignore id("+expr+")\n");});
    auto shadowed=compile(source+R"LANG(function shadowed() -> List[Bool]:
    val id = x => x
    val wrap = (n: Int) => [false]
    return id(wrap(1))
)LANG");
    check(interpret(shadowed,"shadowed").str()=="[false]","local producer hides the global generic function");
    rejects("E_TYPE",[&]{compile(source+R"LANG(function bad():
    val id = x => x
    ignore id(wrap(42))
    ignore id(wrap(false))
)LANG");});
}

void lambda_alias_inputs() {
    auto m=compile(R"LANG(function retain[T](items: List[T], f: (T) -> Bool effects []) -> List[T]:
    var out: List[T] = []
    for item in items:
        if f(item):
            out.append(item)
    return out
function signed_items() -> Bool:
    val positive = x => x > 0
    val predicate = positive
    val ints = retain([-1, 0, +3], predicate)
    val above = x => x > 0.0
    val check = above
    val floats = retain([-1.0, 0.0, +3.0], check)
    return ints == [3] and floats == [3.0]
function snapshot() -> Int:
    var offset = 1
    val add = (a, b: Int) => offset + a + b
    offset = 100
    val copy = add
    val again = copy
    return 40 |> again(it, 1)
function shadow(n: Text) -> Int:
    val inc = x => x + 1
    if true:
        val n: Int = 41
        val copy = inc
        val inc = (x: Bool) => x
        assert inc(true)
        return copy(n)
    return 0
function exported() -> (Int) -> Int effects []:
    val inc = x => x + 1
    val alias = inc
    return alias
function effect() -> Int:
    val read = x => Shared(x).get()
    val alias = read
    return alias(42)
function narrow(n: UInt[8]) -> UInt[8]:
    val id = x => x
    val a = id
    val b = id
    ignore a(1)
    return b(n)
function typed() -> Int:
    val id = x => x
    val alias = id
    val f: (Int) -> Int effects [] = alias
    return f(42)
)LANG");
    check(interpret(m,"signed_items").str()=="true","signed integer and float lists supply alias inputs");
    for (auto name:{"snapshot","effect","typed"})
        check(interpret(m,name).str()=="42","alias preserves capture, effects and callable context");
    check(m.function("effect").inferred_effects==effect_identity,"alias retains identity effect");
    check(interpret(m,"shadow",{Value::blob(Type::text(),"outer")}).str()=="42",
        "alias uses original declaration depth and survives shadowing");
    check(interpret(m,"narrow",{Value::integer(Type::natural(8),llvm::APInt(8,42))}).str()=="42",
        "different aliases share numeric constraints");
    rejects("E_TYPE",[]{compile(R"LANG(function bad():
    val id = x => x
    val copy = id
    ignore copy(true)
    ignore id(42)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function bad():
    val id = x => x
    val copy = id
    if true:
        val copy = (n: Int) => n
        ignore copy(42)
)LANG");});
    rejects("E_INFER",[]{compile(R"LANG(function bad():
    val id = x => x
    var copy = id
    ignore copy(42)
)LANG");});
}

void lambda_call_inputs() {
    auto m=compile(R"LANG(function inc() -> Int:
    val inc = x => x + 1
    return inc(41)
function snapshot(n: Int) -> Int:
    var offset = n
    val add = (a, b: Int) => offset + a + b
    offset = 0
    return add(1, 0)
function pipe(n: Int) -> Int:
    val add = (a, b) => a + b
    return n |> add(1, it)
function later() -> Int:
    val id = x => x
    val answer = 42
    return id(answer)
function generic[T](x: T) -> T:
    val id = a => a
    return id(x)
function effect(n: Int) -> Int:
    val io = x => Shared(x).get()
    return generic(io(n) + 1)
function narrow(n: UInt[8]) -> UInt[8]:
    val id = x => x
    ignore id(1)
    return id(n)
function compound() -> Bool:
    val id = a => a
    val eq = (a, b) => a == b
    return eq(id("a"), "a") and eq("b", id("b"))
function shadow(n: Text) -> Int:
    if true:
        val inc = x => x + 1
        val n: Int = 41
        return inc(n)
    return 0
function higher(n: Int) -> Int:
    val create = effect
    val use = f => f(n)
    return use(create)
function in_loop(n: Int) -> Int:
    var total = 0
    for i in range(n):
        val inc = x => x + 1
        total += inc(i)
    return total
)LANG");
    for (auto name:{"inc","later"}) check(interpret(m,name).str()=="42","infer from literal or later local");
    for (auto name:{"snapshot","pipe","effect"})
        check(interpret(m,name,{integer("41")}).str()=="42","call inputs preserve captures, pipeline position and generic arguments");
    check(m.function("effect").inferred_effects==effect_identity &&
        m.function("higher").inferred_effects==effect_identity,"implicit inputs retain direct and higher-order effects");
    check(interpret(m,"shadow",{Value::blob(Type::text(),"outer")}).str()=="42","later local hides outer input type");
    check(interpret(m,"narrow",{Value::integer(Type::natural(8),llvm::APInt(8,42))}).str()=="42",
        "concrete input constrains earlier integer literal");
    check(interpret(m,"compound").str()=="true","different calls supply different parameter types");
    check(interpret(m,"in_loop",{integer("3")}).str()=="6","lambda declared inside loop");
    rejects("E_LITERAL",[]{compile(R"LANG(function bounded(n: UInt[8]) -> UInt[8]:
    val id = x => x
    ignore id(256)
    return id(n)
)LANG");});
}

void typed_lambdas() {
    auto m=compile(R"LANG(type Number = Int
function identity[T](x: T) -> T:
    val id = (v: T) => v
    return id(x)
function add(n: Int) -> Int:
    var offset = n
    val shift = (x: Number) => x + offset
    offset = 0
    val apply = (f: (Int) -> Int effects [], x: Int) => f(x)
    return apply(shift, identity(1))
function nested(n: Int) -> Int:
    val plus = (x: Int) => (y: Int) => Shared(x + y).get()
    val inc = plus(1)
    return inc(n)
function partial(n: Int) -> Int:
    val plus: (Int, Int) -> Int effects [] = (x: Int, y) => x + y
    return n |> ((x: Int) => plus(x, 1))
function mapper[T](f: (T) -> Int effects []) -> (T) -> Int effects []:
    return f
function specialized(n: Int) -> Int:
    val inc = mapper((v: Int) => v + 1)
    return inc(n)
function narrow() -> UInt[8]:
    return 42 |> ((x: UInt[8]) => x)
)LANG");
    for (auto name:{"add","nested","partial","specialized"})
        check(interpret(m,name,{integer("41")}).str()=="42","typed lambda, nested and contextual inputs");
    check(m.function("nested").inferred_effects==effect_identity && !m.function("add").inferred_effects,
        "typed lambdas infer effects independently");
    check(interpret(m,"narrow").str()=="42","typed pipeline input constrains literal");
}

void inferred_thunks() {
    auto m=compile(R"LANG(function inc(x: Int) -> Int:
    return x + 1
function snapshot(n: Int) -> Int:
    var count = n
    val read = () => count + 1
    count = 0
    return read()
function fresh(n: Int) -> Int:
    return Shared(n).get()
function call(n: Int) -> Int:
    val create = () => fresh(n)
    return create()
function idle(n: Int) -> Int:
    effects []
    val create = () => fresh(n)
    ignore create
    return n
function nested(n: Int) -> Int:
    val make = () => (() => Shared(n).get())
    val read = make()
    return read()
function generic[T](x: T) -> T:
    val f = () => x
    return f()
function number() -> Int:
    val f = () => 42
    return generic(f())
function choose(n: Int) -> Int:
    val f = () => inc
    val cb = f()
    return cb(n)
function optional(n: Option[Int]) -> Option[Int]:
    val f = () => Some(n? + 1)
    return f()
function checked(n: Int) -> Result[Int, Bool]:
    if n == 0:
        return Err(true)
    return Ok(n)
function result(n: Int) -> Result[Int, Bool]:
    val f = () => Ok(checked(n)? + 1)
    return f()
function options() -> Bool:
    return optional(Some(2)) == Some(3) and optional(None) == None
function results() -> Bool:
    return result(2) == Ok(3) and result(0) == Err(true)
function sibling(n: Int) -> Int:
    effects []
    val effectful = () => Shared(n).get()
    val pure = () => n
    ignore effectful
    return pure()
)LANG");
    check(interpret(m,"snapshot",{integer("41")}).str()=="42","nullary lambda snapshots mutable input");
    check(interpret(m,"number").str()=="42" && interpret(m,"choose",{integer("41")}).str()=="42",
        "infer constant, generic capture and function-valued result");
    check(m.function("call").inferred_effects==effect_identity &&
        !m.function("idle").inferred_effects && !m.function("sibling").inferred_effects,
        "creation stays pure, invocation sees transitive effects, sibling bounds are independent");
    check(m.function("nested").inferred_effects==effect_identity &&
        interpret(m,"nested",{integer("41")}).str()=="41","nested lambdas retain their own result and effects");
    check(interpret(m,"options").str()=="true" && interpret(m,"results").str()=="true",
        "local propagation in inferred Option and Result lambdas");
}

void closures() {
    auto m=compile(R"LANG(type Fn = (Int) -> Int effects []
type Thunk = () -> Int effects []
function make_adder(offset: Int) -> Fn:
    effects []
    return value => value + offset
function nested(offset: Int) -> () -> (Fn) effects []:
    effects []
    return () => (value => value + offset)
function use[T](callback: (T) -> T effects [], value: T) -> T:
    return callback(value)
function main() -> (Int, Int, Int, Int, Int):
    var offset = 5
    val first: Fn = value => value + offset
    offset = 9
    val second = make_adder(10)
    val third: Fn = value => first(second(value))
    val factory = nested(7)
    val inner = factory()
    val simple: Fn = offset => offset
    return (first(1), second(1), third(1), inner(1), use(value => simple(value), 3))
function snapshot_borrow(borrow source: Text) -> () -> Text effects []:
    effects []
    return () => source
function borrow_test() -> Text:
    var text = "before"
    val callback = snapshot_borrow(text)
    text = "after"
    return callback()
function result_value(x: Int) -> Result[Int, Bool]:
    if x == 0:
        return Err(true)
    return Ok(x)
function result_closure(x: Int) -> Result[Int, Bool]:
    val callback: (Int) -> Result[Int, Bool] effects [] = value => Ok(result_value(value)? + 1)
    return callback(x)
function effect_factory(x: Int) -> () -> Int effects [identity]:
    effects []
    return () => Shared(x).get()
function effect_call() -> Int:
    return effect_factory(5)()
function base() -> Int:
    effects []
    return 1
function chain(n: Int) -> Int:
    effects []
    var callback: Thunk = base
    for i in range(0, n):
        val previous = callback
        callback = () => previous()
    return 0
function two_params() -> Int:
    val cb: (Int, Int) -> Int effects [] = (a, b) => a + b
    val discard: (Int, Int) -> Int effects [] = (_, _) => 9
    return cb(1, 2) + discard(4, 5)
function pipeline() -> Int:
    val pair = (3, 7)
    val offset = 5
    val swapped = pair |> (p => p[1] - p[0])
    return swapped |> (x => x + offset) |> (y => y * 2)
function pipeline_result(x: Int) -> Result[Int, Bool]:
    val value = x |> (v => result_value(v))?
    return Ok(value + 1)
function local_propagation(x: Int) -> Result[Int, Bool]:
    val value: Int = x |> (v => Ok(result_value(v)? + 1))?
    return Ok(value)
function bump(inout offset: Int) -> Int:
    offset += 1
    return 10
function pipe_order() -> (Int, Int):
    var offset = 1
    val value = bump(inout offset) |> (input => input + offset)
    return (value, offset)
function cleanup() -> Int:
    val callback: (Int) -> Result[Int, Bool] effects [] = x => Ok(result_value(x)?)
    defer:
        val cb: (Int) -> Result[Int, Bool] effects [] = x => Ok(result_value(x)?)
        ignore cb(0)
    ignore callback(0)
    return 2
)LANG");
    check(interpret(m,"main").str()=="(6, 11, 16, 8, 3)","escaping, nested, shadowed, generic and captured callback lambda");
    check(interpret(m,"borrow_test").data=="before","escaping closure snapshots borrowed input");
    auto good=interpret(m,"result_closure",{integer("2")});auto bad=interpret(m,"result_closure",{integer("0")});
    check(good.elements[0].str()=="3" && bad.bits.getZExtValue()==1,"lambda propagation has its own Result boundary");
    check(m.function("effect_factory").inferred_effects==0 && m.function("effect_call").inferred_effects==effect_identity,
        "closure allocation is distinct from invoking an effectful body");
    check(interpret(m,"effect_call").str()=="5","invoke effectful closure");
    check(interpret(m,"two_params").str()=="12" && interpret(m,"cleanup").str()=="2","parameter list, discard and defer-local lambda");
    check(interpret(m,"pipeline").str()=="18","direct pipeline lambda infers result, captures and supports reordered tuple arguments");
    check(interpret(m,"pipeline_result",{integer("2")}).elements[0].str()=="3" &&
          interpret(m,"pipeline_result",{integer("0")}).bits.getZExtValue()==1,"pipeline lambda propagation scope");
    check(interpret(m,"local_propagation",{integer("2")}).elements[0].str()=="3" &&
          interpret(m,"local_propagation",{integer("0")}).bits.getZExtValue()==1,"local propagation inside contextual pipe lambda");
    check(interpret(m,"pipe_order").str()=="(12, 2)","pipe evaluates source before closure captures");
    check(interpret(m,"chain",{integer("4096")}).str()=="0","iterative closure release");
    const auto header=std::string(R"LANG(type Fn = (Int) -> Int effects []
function mapper[T](f: (Option[T]) -> Int effects []) -> Int:
    ignore f
    return 42
function modify(inout value: Int) -> Int:
    value += 1
    return value
function consume(take value: Int) -> Int:
    return value
function result_value(value: Int) -> Result[Int, Bool]:
    return Ok(value)
)LANG");
    for (const auto& [code,body]:std::vector<std::pair<std::string,std::string>>{
        {"E_INFER","    val f = () => None\n"},
        {"E_INFER","    val f = () => []\n"},
        {"E_PROPAGATE","    val f = () => Some(1)? + 1\n"},
        {"E_MUTABILITY","    var n = 1\n    val f = () => modify(inout n)\n"},
        {"E_MOVE","    val n = 1\n    val f = () => consume(take n)\n"},
        {"E_MUST_USE","    val r = result_value(1)\n    val f = () => r\n"},
        {"E_EFFECT","    effects []\n    val f = () => Shared(0).get()\n    ignore f()\n"},
        {"E_EFFECT","    val f: () -> Int effects [] = () => Shared(0).get()\n"},
        {"E_MUST_USE","    val f = (_: Result[Int, Bool]) => 1\n"},
        {"E_TYPE","    val f = (x: Int) => x\n    ignore f(false)\n"},
        {"E_TYPE","    val f = mapper((x: Int) => x)\n"},
        {"E_INFER","    val f = (x: Int, y) => x\n"},
        {"E_TYPE","    val f: Fn = (x: Bool) => 1\n"},
        {"E_EFFECT","    effects []\n    val f = (x: Int) => Shared(x).get()\n    ignore f(1)\n"},
        {"E_EFFECT","    val f: Fn = (x: Int) => Shared(x).get()\n"},
        {"E_INFER","    val f = x => x\n    val g: (Int) -> Int effects [] = f => f(1)\n"},
        {"E_INFER","    val f = x => x\n    if true:\n        val f = (y: Bool) => y\n        ignore f(true)\n"},
        {"E_TYPE","    val id = x => x\n    ignore id(1)\n    ignore id(\"a\")\n"},
        {"E_EFFECT","    effects []\n    val f = x => Shared(x).get()\n    ignore f(1)\n"},
        {"E_MUST_USE","    val r = result_value(1)\n    val f = _ => 1\n    ignore f(r)\n"},
        {"E_INFER","    val f = x => x\n    for i in range(2):\n        val f = x => x\n        ignore f(i)\n"},
        {"E_INFER","    val f = x => x\n    match 1:\n        case val f:\n            ignore f(1)\n"},
        {"E_TYPE","    val f = x => x\n    if true:\n        ignore f(1)\n    else:\n        ignore f(\"a\")\n"},
        {"E_EFFECT","    effects []\n    val f = x => Shared(x).get()\n    if true:\n        ignore f(0)\n"},
        {"E_INFER","    val callback = x => x\n"},
        {"E_ARGUMENT","    val callback: Fn = () => 1\n"},
        {"E_NAME","    val callback: (Int, Int) -> Int effects [] = (x, x) => x\n"},
        {"E_MUTABILITY","    var value = 1\n    val callback: Fn = x => modify(inout value)\n"},
        {"E_MOVE","    val value = 1\n    val callback: Fn = x => consume(take value)\n"},
        {"E_MOVE","    val value = 1\n    ignore consume(take value)\n    val callback: Fn = x => x + value\n"},
        {"E_MUST_USE","    val pending = result_value(1)\n    val callback: () -> Result[Int, Bool] effects [] = () => pending\n"},
        {"E_MUST_USE","    val callback: (Result[Int, Bool]) -> Int effects [] = _ => 1\n"},
        {"E_EFFECT","    val callback: Fn = x => Shared(x).get()\n"},
        {"E_TYPE","    val callback: Fn = x => true\n"},
    }) rejects(code,[&]{compile(header+"function main():\n"+body);});
    // Recursive storage shape is a value graph property, not the public
    // callable signature. The raw verifier rejects captured functions
    // reached through the no-environment reference operation.
    auto ftype=Type::callable({},Type::unit(),{},0);
    Function target{"lifted",{{0,Type::unit()}},Type::unit(),{{{},{},{ExitKind::Return,0,{},{}}}},{}};
    target.borrowed_parameters={true};target.capture_count=1;
    Function forge{"forge",{},ftype,{{{},{{{0,ftype},Op::FunctionRef,{},{},"lifted",{}}},{ExitKind::Return,0,{},{}}}},{}};
    rejects("E_MIR",[&]{VerifiedModule::verify({{target,forge}});});
}

void console_source() {
    auto m=compile(R"LANG(function output(text: Text) -> Result[Unit, ConsoleError]:
    return text |> console.write_line

function suppressed() -> Result[Unit, ConsoleError]:
    return console.write("")

struct Endpoint:
    write: (Text) -> Result[Unit, ConsoleError] effects []

function fake(text: Text) -> Result[Unit, ConsoleError]:
    effects []
    return Ok(())

function shadow() -> Result[Unit, ConsoleError]:
    val console = Endpoint(write = fake)
    return console.write("local")
)LANG");
    check(m.function("output").inferred_effects==effect_io && m.function("suppressed").inferred_effects==effect_io,
        "console pipeline and conservative effect of empty write");
    check(m.function("shadow").inferred_effects==0 && interpret(m,"shadow").bits.isZero(),
        "lexical local console shadows intrinsic namespace");
    rejects("E_MUST_USE",[]{compile("function f():\n    console.write(\"unhandled\")\n");});
    rejects("E_EFFECT",[]{compile("function f():\n    effects []\n    ignore console.write(\"x\")\n");});
    rejects("E_EFFECT",[]{compile("function f():\n    effects []\n    g()\nfunction g():\n    ignore console.write(\"x\")\n");});
    rejects("E_EFFECT",[]{compile("function f():\n    effects []\n    defer:\n        ignore console.write_line(\"x\")\n    pass\n");});
    rejects("E_EFFECT",[]{compile("function observe(r: Result[Unit, ConsoleError]) -> Bool:\n    ignore r\n    return true\nfunction f():\n    requires true or observe(console.write(\"x\"))\n    pass\n");});
    rejects("E_TYPE",[]{compile("function f():\n    ignore console.write(b\"x\")\n");});
    rejects("E_ARGUMENT",[]{compile("function f():\n    ignore console.write()\n");});
    rejects("E_ARGUMENT",[]{compile("function f():\n    val text = \"x\"\n    ignore console.write(borrow text)\n");});
    rejects("E_NAME",[]{compile("enum ConsoleError:\n    Other\n");});
}

void formatted_text() {
    auto m=compile(R"LANG(function lookup(name: Text) -> Text:
    return name
function result() -> Result[Int, Bool]:
    return Ok(42)
function source() -> Result[Text, Bool]:
    val signed: Int[7] = -64
    val unsigned: UInt[7] = 127
    return Ok(f"{{{lookup("same")}}}/{f"{'💡'}"}/{signed}/{unsigned}/{result()?}/{false}")
function triples() -> Text:
    return f"""first
{"second"}\u{7d}
"""
function literals() -> Text:
    return f"{{\x7B{r"#"}\u{7D}}}\0{1}"
function only_text() -> Text:
    return f"{{escaped}}"
function raw_prefix_text() -> Text:
    return f"""r"\n{1}r"\0"""
function empty() -> Text:
    return f""
)LANG");
    auto result=interpret(m,"source");
    check(result.bits.isZero() && result.elements[0].data=="{same}/💡/-64/127/42/false","formatted scalar fields and nested same-quote strings");
    check(interpret(m,"triples").data=="first\nsecond}\n","outer multiline text");
    check(interpret(m,"literals").data==std::string("{{#}}\0" "1",7),"escapes and doubled braces preserve data and NUL");
    check(interpret(m,"only_text").data=="{escaped}" && interpret(m,"empty").data.empty(),"literal-only and empty f-Text");
    check(interpret(m,"raw_prefix_text").data==std::string("r\"\n1r\"\0",7),
          "formatted fragments beginning with raw-like characters still decode escapes");
    auto crlf=compile("function main() -> Text:\r\n    return f\"\"\"a\r\n{\"b\"}\"\"\"\r\n");
    check(interpret(crlf,"main").data=="a\nb","CRLF in outer triple Text uses existing literal rules");
    auto script=compile(R"LANG(function failure() -> Result[Int, Bool]:
    return Err(true)
val value = f"{failure()?}"
assert false
)LANG");
    check(interpret(script,script.entrypoint().name).bits.getZExtValue()==1,"interpolation shares the root Result boundary");
    rejects("E_SYNTAX",[]{compile("ignore f\"{}\"\n");});
    rejects("E_SYNTAX",[]{compile("ignore f\"plain } text\"\n");});
    rejects("E_SYNTAX",[]{compile("ignore f\"{1:x}\"\n");});
    rejects("E_SYNTAX",[]{compile("ignore f\"{1 # comment}\"\n");});
    rejects("E_SYNTAX",[]{compile("ignore f\"\"\"{1\r\n}\"\"\"\n");});
    rejects("E_SYNTAX",[]{compile("ignore f\"\"\"{\"\"\"a\nb\"\"\"}\"\"\"\n");});
    rejects("E_SYNTAX",[]{compile("ignore f\"{(1]}\"\n");});
    rejects("E_LITERAL",[]{compile("ignore f\"\\{1}\"\n");});
    rejects("E_LITERAL",[]{compile(R"LANG(ignore f"{lookup("\q") ]}"
)LANG");});
    try {
        compile("ignore f\"{(x\"\n");
        check(false,"unclosed field should be rejected");
    } catch (const Diagnostic& d) {
        check(d.code=="E_SYNTAX" && d.span.begin==9 && d.related.size()==2 &&
              d.related[0].span.begin==12 && d.related[1].span.begin==10,
              "unclosed field identifies the apparent quote and the inner delimiter");
    }
    rejects("E_LITERAL",[]{compile("ignore f\"\\01{2}\"\n");});
    rejects("E_LITERAL",[]{compile("ignore f\"\"\"{1f\"\n");});
    rejects("E_TYPE",[]{compile(R"LANG(ignore f"{b"x"}"
)LANG");});
    rejects("E_MUST_USE",[]{compile(R"LANG(function pending() -> Result[Int, Bool]:
    return Ok(1)
ignore f"{pending()}"
)LANG");});
    rejects("E_CONTROL",[]{compile(R"LANG(function pending() -> Result[Int, Bool]:
    return Ok(1)
defer:
    ignore f"{pending()?}"
)LANG");});
    rejects("E_UNSUPPORTED",[]{compile("assert false, f\"{1}\"\n");});
    std::string many="function main() -> Text:\n    return f\"";
    for (std::size_t n=0;n<=maximum_text_join_parts;++n) many+="{1}";
    check(run(many+"\"\n").data==std::string(maximum_text_join_parts+1,'1'),"group formatted text with one trailing field");
}

void implicit_scripts() {
    auto plain=compile(R"LANG(val first = double(3)
function double(x: Int) -> Int:
    return x * 2
var total = first
for n in [1, 2, 3]:
    total += n
assert total == 12
)LANG");
    check(plain.entrypoint().implicit_script && !plain.entrypoint().entry_attribute &&
          plain.entrypoint().result==Type::unit() && plain.entrypoint().parameters.empty() &&
          interpret(plain,plain.entrypoint().name)==Value::unit(),"root locals and forward declarations in script");
    check(interpret(plain,"double",{Value::big_integer(llvm::APInt(3,1))}).str()=="2","named functions do not execute script");
    auto pass=compile("pass\n");
    check(pass.entrypoint().implicit_script && pass.entrypoint().result==Type::unit(),"pass still selects a script");
    rejects("E_ENTRY",[]{compile("# comment only\n").entrypoint();});
    rejects("E_ENTRY",[]{compile("function main():\n    pass\n").entrypoint();});
    auto success=compile(R"LANG(type Number = Int
function value(x: Number) -> Result[Number, Bool]:
    return Ok(x)
val number = 7 |> (x => value(x))?
var values = [0, 1]
values[value(0)?] = number
match true:
    case true if value(1)? == 1:
        assert values[0] == 7
    case _:
        assert false
)LANG");
    auto expected=Type::result(Type::unit(),Type::boolean());
    check(success.entrypoint().result==expected &&
          interpret(success,success.entrypoint().name)==Value::variant(expected,0,{Value::unit()}),
          "script infers one error type from pipe lambda, index and match guard");
    auto failure=compile(R"LANG(function value() -> Result[Int, Bool]:
    return Err(true)
val n = value()?
assert false
)LANG");
    check(failure.entrypoint().result==expected &&
          interpret(failure,failure.entrypoint().name)==Value::variant(expected,1,{Value::boolean(true)}),
          "script propagation returns actual error and skips later work");
    auto closure=compile(R"LANG(function value(x: Int) -> Result[Int, Bool]:
    return Ok(x)
val callback: (Int) -> Result[Int, Bool] effects [] = x => Ok(value(x)?)
ignore callback(1)
)LANG");
    check(closure.entrypoint().result==Type::unit() && interpret(closure,closure.entrypoint().name)==Value::unit(),
          "nested lambda has its own Result boundary");
    auto typed=compile("val value: Result[Int, Bool] = Err(false)\nignore value?\n");
    check(typed.entrypoint().result==expected && interpret(typed,typed.entrypoint().name).bits.getZExtValue()==1,
          "explicit operand context with inferred script result");
    auto named=compile(R"LANG(function wrapper(ok: Bool) -> Result[Int]:
    return source(ok)
function source(ok: Bool) -> Result[Int]:
    if not ok:
        return Err("failed")
    return Ok(42)
)LANG");
    auto contract=Type::result(Type::big_integer(),Type::text());
    check(named.function("wrapper").result==contract &&
          interpret(named,"wrapper",{Value::boolean(false)})==Value::variant(contract,1,{Value::blob(Type::text(),"failed")}),
          "a named forward reference exposes its concrete inferred error");
    auto instances=compile(R"LANG(function denied[T](reason: T) -> Result[Int]:
    return Err(reason)
function text_reason() -> Result[Int]:
    return denied("failed")
function flag_reason() -> Result[Int]:
    return denied(false)
)LANG");
    auto flag=Type::result(Type::big_integer(),Type::boolean());
    check(instances.function("text_reason").result==contract &&
          instances.function("flag_reason").result==flag &&
          interpret(instances,"flag_reason")==Value::variant(flag,1,{Value::boolean(false)}) &&
          interpret(instances,"text_reason")==Value::variant(contract,1,{Value::blob(Type::text(),"failed")}),
          "generic error inference publishes independent concrete signatures without a session");
    auto mixed=compile(R"LANG(function first() -> Result[Unit, Bool]:
    return Ok(())
function second() -> Result[Unit, Text]:
    return Err("details")
if false:
    first()?
else:
    second()?
first()?
)LANG");
    const auto& errors=mixed.entrypoint().result.type_arguments.at(1);
    auto observed=interpret(mixed,mixed.entrypoint().name);
    check(errors.is_sum() && errors.fields==std::vector<std::string>{"Bool","Text"} &&
          observed==Value::variant(mixed.entrypoint().result,1,{Value::variant(errors,1,{Value::blob(Type::text(),"details")})}),
          "script preserves typed error payload and deduplicates repeated propagation");
    auto nested_results=Type::list(mixed.entrypoint().result);
    check(nested_results.str()=="List[Result[Unit, <errors>[Bool, Text]]]" &&
          nested_results.display()=="List[Result[Unit, Bool | Text]]" &&
          observed.str()=="Result[Unit, Bool | Text].Err(error = Text(\"details\"))",
          "inferred error display is distinct from canonical type keys");
    rejects("E_ENTRY",[]{compile("pass\n@entry\nfunction start():\n    pass\n");});
    rejects("E_ENTRY",[]{compile("@entry\nfunction start():\n    pass\nval x = 1\n");});
    rejects("E_CONTROL",[]{compile("return\n");});
    rejects("E_CONTROL",[]{compile("if true:\n    return match true:\n        case _:\n            1\n");});
    rejects("E_CONTROL",[]{compile("break\n");});
    rejects("E_CONTROL",[]{compile("defer:\n    console.write_line(\"x\")?\n");});
    rejects("E_MUST_USE",[]{compile("console.write_line(\"unhandled\")\n");});
    rejects("E_MUST_USE",[]{compile("val pending = console.write_line(\"unhandled\")\npass\n");});
    rejects("E_PROPAGATE",[]{compile("1?\n");});
    rejects("E_NAME",[]{compile("val local = 1\nfunction f() -> Int:\n    return local\n");});
    rejects("E_UNSUPPORTED",[]{compile("import thing\n");});
    auto ast=frontend::parse("pass\n","script.lsyn");
    check(ast.script_span && ast.script_body.empty(),"explicit pass presence in parser-independent AST");
    auto ready=hir::prepare(ast);
    check(!ready.signatures.contains(std::string(implicit_script_name)),"script does not have placeholder callable signature");
    auto malformed=frontend::parse("val x = 1\n","raw.lsyn");
    malformed.script_span.reset();
    rejects("E_HIR",[&]{hir::compile(malformed);});
    auto forge=frontend::parse("function f():\n    pass\n","raw.lsyn");
    forge.functions[0].name=std::string(implicit_script_name);
    rejects("E_NAME",[&]{hir::compile(forge);});
    Module raw=pass.get();
    Function illicit{"call_script",{},Type::unit(),{{{},{{{0,Type::unit()},Op::Call,{},{},
        std::string(implicit_script_name),{}}},{ExitKind::Return,0,{},{}}}},{}}; 
    raw.functions.push_back(illicit);
    rejects("E_MIR",[&]{VerifiedModule::verify(raw);});
}

void entrypoints() {
    auto m=compile(R"LANG(@entry
function launch(args: List[Text]) -> ExitStatus:
    if args.length() == 0:
        return ExitStatus(255)
    return ExitStatus(0)

function ordinary() -> ExitStatus:
    val args: List[Text] = []
    return launch(args)
)LANG");
    check(m.entrypoint().name=="launch" && interpret(m,"ordinary").elements[0].bits.getZExtValue()==255,
        "explicit entry selection and ordinary calls");
    check(compile("@entry\nfunction launch():\n    pass\n").entrypoint().result==Type::unit(),"implicit Unit entry");
    check(compile("@entry\nfunction launch() -> Result[ExitStatus, Bool]:\n    return Ok(ExitStatus(3))\n").entrypoint().result.is_result(),"Result entry");
    rejects("E_ENTRY",[]{compile("function main():\n    pass\n").entrypoint();});
    rejects("E_ENTRY",[]{compile("@entry\nfunction launch[T]():\n    pass\n");});
    rejects("E_ENTRY",[]{compile("@entry\nfunction launch():\n    pass\n@entry\nfunction second():\n    pass\n");});
    rejects("E_ENTRY",[]{compile("@entry\nfunction launch(borrow args: List[Text]):\n    pass\n");});
    rejects("E_ENTRY",[]{compile("@entry\nfunction launch(args: Text):\n    pass\n");});
    rejects("E_ENTRY",[]{compile("@entry\nfunction launch() -> UInt[8]:\n    return 0\n");});
    rejects("E_ENTRY",[]{compile("@entry\nstruct Data:\n    pass\n");});
    rejects("E_SYNTAX",[]{compile("@entry()\nfunction launch():\n    pass\n");});
    rejects("E_NAME",[]{compile("type ExitStatus = Int\n");});
    rejects("E_LITERAL",[]{compile("@entry\nfunction launch() -> ExitStatus:\n    return ExitStatus(256)\n");});
    rejects("E_LITERAL",[]{compile("@entry\nfunction launch() -> ExitStatus:\n    return ExitStatus(-1)\n");});
    auto annotated_method=frontend::parse("extend Int:\n    function launch():\n        pass\n","raw.lsyn");
    annotated_method.method_groups[0].methods[0].entry_attribute=Span{"raw.lsyn",0,1};
    rejects("E_ENTRY",[&]{hir::compile(annotated_method);});
    auto annotated_interface=frontend::parse("interface Launch:\n    function launch(self: Self)\n","raw.lsyn");
    annotated_interface.interfaces[0].methods[0].entry_attribute=Span{"raw.lsyn",0,1};
    rejects("E_ENTRY",[&]{hir::compile(annotated_interface);});

}

}
int main() {
    try {
        header_origins();
        record_fold();
        source(); negatives(); native_source(); tuple_source(); named_product_source(); enum_source(); result_source(); generic_functions(); interface_methods(); parameterized_interfaces(); function_contracts(); refinements(); checked_conversions(); checked_construction(); text_bytes(); characters_sequences(); arrays(); contextual_literals(); pattern_ergonomics(); sequence_coverage(); pipeline_ergonomics(); indexed_assignment(); dynamic_lists(); mean_contract(); for_loops(); iterator_protocol(); access_modes(); deferred_cleanup(); consuming_arguments(); shared_identity(); effects(); callback_fields(); callback_parameters(); callback_captures(); callable_values(); initializer_peer_lambda_inputs(); generic_peer_lambda_inputs(); collection_peer_lambda_inputs(); peer_lambda_inputs(); match_lambda_inputs(); assignment_lambda_inputs(); aggregate_lambda_inputs(); nested_contextual_lambda_inputs(); contextual_lambda_inputs(); chained_lambda_inputs(); iterable_lambda_inputs(); passed_lambda_inputs(); nested_lambda_inputs(); local_callee_inputs(); sibling_inputs(); returned_function_inputs(); checked_constructor_inputs(); returned_constructor_inputs(); returned_collection_inputs(); returned_product_inputs(); returned_parameter_inputs(); variant_lambda_inputs(); constructor_lambda_inputs(); struct_binding_inputs(); tuple_binding_inputs(); match_binding_inputs(); assignment_sequence_inputs(); intervening_lambda_inputs(); reverse_lambda_inputs(); composed_lambda_inputs(); producer_lambda_inputs(); lambda_alias_inputs(); lambda_call_inputs(); typed_lambdas(); inferred_thunks(); closures(); entrypoints(); console_source(); implicit_scripts(); formatted_text(); repl_input();
        std::cout<<"Frontend: "<<checks<<" checks, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr<<"FAILED: "<<e.what()<<'\n';
        return 1;
    }
}
