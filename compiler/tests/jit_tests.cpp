#include "lang/jit.hpp"
#include "../src/test_runner.hpp"
#include "../src/shrink_bytes.hpp"
#include "lang/frontend.hpp"
#include "lang/numeric.hpp"
#include "lang/session.hpp"
#include <iostream>
#include <functional>
#include <thread>

using namespace lang;
namespace {
std::size_t checks{};
void check(bool ok,std::string_view message) {
    ++checks;
    if (!ok) throw std::runtime_error(std::string(message));
}
void reject(std::string_view code,const std::function<void()>& fn,std::string_view message={}) {
    ++checks;
    try { fn(); }
    catch (const Diagnostic& d) {
        if (d.code==code && (message.empty() || d.what()==message)) return;
        throw std::runtime_error("unexpected "+d.code+": "+d.what());
    }
    throw std::runtime_error("missing diagnostic "+std::string(code));
}
VerifiedModule program(std::string_view body) {
    return hir::compile(frontend::parse(body,"jit.lsyn"));
}
Value big(std::string_view value) { return numeric::parse_integer(value); }
void profiled_process() {
    auto parent=program(R"LANG(var values = [1]
ignore stdout.write_line("run")
values.append(2)
assert values.length() == 2
)LANG");
    auto child=program(R"LANG(val numbers = [1, 2, 3]
assert numbers.length() == 0
)LANG");
    for (bool split:{false,true}) {
        ProcessObjectCache cache(4*1024*1024,split);
        auto plain=cache.compile(parent);
        auto profiled=cache.compile(parent,{},{},true);
        check(!profiled.reused && plain.artifact->object!=profiled.artifact->object,
              "profiled process never reuses a plain wrapper");
        check(cache.compile(parent,{},{},true).reused,"same profile retains its objects");
        check(!cache.compile(parent).reused,"plain build drops instrumented bodies");
    }
    auto outer=JitProgram::compile_profiled_process(parent);
    auto inner=JitProgram::compile_profiled_process(child);
    struct Nested {
        JitProgram& inner;
        bool entered{},ok{};
    } state{inner};
    syntrel_console_sink sink{&state,[](void* context,uint32_t,const uint8_t*,uint64_t size,uint64_t* written)->int32_t {
        auto& state=*static_cast<Nested*>(context);
        *written=size;
        if (state.entered) return 0;
        state.entered=true;
        DataCosts rows;
        try {state.inner.execute_process({},nullptr,nullptr,&rows);}
        catch (const Diagnostic& failure) {
            state.ok=failure.code=="E_ASSERT" && rows.sites.size()==1 && rows.sites.begin()->second.bytes==152;
        }
        return 0;
    }};
    DataCosts rows;
    ExecutionMetrics metrics;
    for (unsigned i=0;i<2;++i) {
        state.entered=state.ok=false;
        outer.execute_process({},&sink,&metrics,&rows);
        check(state.ok,"nested process captures only its charges before failure");
        check(rows.sites.size()==2 && metrics.list_work_bytes==112,"restore enclosing recorder after callback failure");
        for (const auto& entry:rows.sites) check(entry.second.calls==1,"each invocation resets profile");
    }
    auto ordinary=JitProgram::compile_process(parent);
    reject("E_JIT",[&]{ordinary.execute_process({},&sink,&metrics,&rows);});
}
void test_outcomes() {
    const Span site{"checks.lsyn",10,16};
    const Diagnostic failed("E_ASSERT","unexpected result",site);
    const Diagnostic other("E_ASSERT","unexpected result",{"checks.lsyn",20,26});
    const Diagnostic limit("E_LIMIT","steps exhausted",site);
    check(!same_reference({},failed) && !same_reference(failed,{}) && !same_reference(failed,other),
          "shrinking must keep the original interpreter outcome");
    // Simulate a backend disagreement with deliberately different programs.
    // The JIT fails on all candidates, the reference only below three bytes.
    auto native=program("function check_input(raw: Bytes):\n    assert raw.byte_length() >= 99\n");
    auto reference=program("function check_input(raw: Bytes):\n    assert raw.byte_length() >= 3\n");
    auto jit=JitProgram::compile(native,"check_input");
    auto run=[&](const std::string& input,bool interpret_only=false)->std::optional<Diagnostic> {
        std::vector<Value> args{Value::blob(Type::bytes(),input)};
        try {
            if (interpret_only) interpret(reference,"check_input",args);
            else jit.execute(args);
        } catch (const Diagnostic& d) { return d; }
        return {};
    };
    std::string bytes="abcdef";
    const auto original=run(bytes),baseline=run(bytes,true);
    check(original && original->code=="E_ASSERT" && !baseline,"native-only failure fixture");
    std::uint64_t remaining=100,limited=0;
    bool complete=shrink_bytes(bytes,remaining,[&](const auto& candidate) {
        return reproduces_failure(candidate,*original,true,baseline,limited,run);
    });
    check(complete && !limited && bytes.size()==3 && !run(bytes,true) && run(bytes),
          "a native-only failure cannot shrink to a shared failure");
    compare_test_outcomes(site,{},{});
    reject("E_ASSERT",[&]{compare_test_outcomes(site,failed,failed);});
    reject("E_TEST_MISMATCH",[&]{compare_test_outcomes(site,failed,{});});
    reject("E_TEST_MISMATCH",[&]{compare_test_outcomes(site,{},failed);});
    reject("E_TEST_MISMATCH",[&]{compare_test_outcomes(site,failed,other);});
    reject("E_TEST_MISMATCH",[&]{compare_test_outcomes(site,failed,limit);});
}
void local_releases() {
    auto m=program(R"LANG(function factorial(n: Int) -> Int:
    var result = 1
    var remaining = n
    while remaining > 1:
        result *= remaining
        remaining -= 1
    return result
)LANG");
    ExecutionLimits limit;
    limit.bigint_live_bytes=56;
    ExecutionMetrics usage;
    auto answer=interpret(m,"factorial",{big("30")},limit,&usage);
    check(answer.str()=="265252859812191058636308480000000" && usage.peak_bigint_bytes==56,
          "factorial exact result and reduced interpreter peak");
    auto tight=limit;
    tight.bigint_live_bytes=55;
    reject("E_LIMIT",[&]{interpret(m,"factorial",{big("30")},tight);});
    for (auto opt:{NativeOptimization::O0,NativeOptimization::O2}) {
        auto jit=JitProgram::compile(m,"factorial",NativeOptions{{},opt});
        ExecutionMetrics native;
        check(jit.execute({big("30")},limit,&native)==answer && native.peak_bigint_bytes==56,
              "factorial JIT releases match interpreter");
        reject("E_LIMIT",[&]{jit.execute({big("30")},tight);});
    }
}
void exact_results() {
    auto m=program(R"LANG(
function echo(text: Text) -> List[Text]:
    ignore console.write_line("once")
    return [text]

function snapshot(text: Text, flag: Bool) -> List[Option[List[Text]]]:
    var row: List[Text] = [text]
    var rows: List[Option[List[Text]]] = [None, Some(row)]
    if flag:
        row.append(text)
        rows[0] = Some(row)
    return rows[::-1]

function choice(flag: Bool) -> Option[Int[32]]:
    if flag:
        return Some(7)
    return None

function identity(flag: Bool) -> Bool:
    return flag
)LANG");
    ExecutionLimits generous;
    generous.list_live_bytes=256ull*1024*1024;
    generous.list_elements=maximum_list_elements;
    auto text=[](std::string value) {return Value::blob(Type::text(),std::move(value));};
    std::string writes;
    syntrel_console_sink sink{&writes,[](void* context,uint32_t,const uint8_t* data,uint64_t size,uint64_t* written)->int32_t {
        static_cast<std::string*>(context)->append(reinterpret_cast<const char*>(data),size);
        *written=size;
        return 0;
    }};
    for (auto opt:{NativeOptimization::O0,NativeOptimization::O2}) {
        JitLimits limits;
        limits.result_bytes=18; // List count + Text length + two UTF-8 bytes
        auto echo=JitProgram::compile(m,"echo",NativeOptions{{},opt},limits);
        check(native_result_capacity(echo.entry(),generous.bigint_bits,generous.bigint_live_bytes,
              generous.blob_bytes,generous.blob_live_bytes,generous.list_elements,generous.list_live_bytes)>128ull*1024*1024,
              "shape estimate exceeds the former host buffer ceiling");
        writes.clear();
        ExecutionMetrics metrics;
        auto result=echo.execute({text("é")},generous,&metrics,&sink);
        check(result.items().size()==1 && result.items()[0]==text("é") && writes=="once\n",
              "exact dynamic result, single evaluation");
        reject("E_LIMIT",[&]{echo.execute({text("abc")},generous,&metrics,&sink);},
               "native result wire buffer exceeds host capacity budget");
        check(writes=="once\nonce\n" && metrics.io_written_bytes==5,"over-limit result does not replay effects");
        check(echo.execute({text("")},generous,nullptr,&sink).items()[0]==text("") && writes=="once\nonce\nonce\n",
              "call after size failure has independent storage");
        // A detached inner row changes the encoded size of the active
        // variant. The cached size must survive replacement and slicing.
        std::vector<Value> args{text("мир"),Value::boolean(true)};
        auto nested=interpret(m,"snapshot",args);
        limits.result_bytes=nested.resources().wire_bytes;
        auto exact=JitProgram::compile(m,"snapshot",NativeOptions{{},opt},limits);
        check(exact.execute(args,generous)==nested,"exact nested result after copy-on-write and slice");
        --limits.result_bytes;
        auto smaller=JitProgram::compile(m,"snapshot",NativeOptions{{},opt},limits);
        reject("E_LIMIT",[&]{smaller.execute(args,generous);});
        args[1]=Value::boolean(false);
        check(smaller.execute(args,generous)==interpret(m,"snapshot",args),"inactive nested List payload");
        limits.result_bytes=4;
        auto choice=JitProgram::compile(m,"choice",NativeOptions{{},opt},limits);
        check(choice.execute({Value::boolean(false)})==interpret(m,"choice",{Value::boolean(false)}),
              "inactive variant consumes no output payload");
        reject("E_LIMIT",[&]{choice.execute({Value::boolean(true)});});
        limits.result_bytes=0;
        auto fixed=JitProgram::compile(m,"identity",NativeOptions{{},opt},limits);
        reject("E_LIMIT",[&]{fixed.execute({Value::boolean(true)});});
    }
}

void managed_tasks() {
    auto m=program(R"LANG(
function change(borrow rows: List[List[(Int, Text)]]) -> List[(Int, Text)]:
    var values = rows[0]
    values.append(values[0])
    return values

function pair(rows: List[List[(Int, Text)]]) -> (List[(Int, Text)], List[(Int, Text)], Text):
    val (left, right) = with val group = tasks.scope():
        val first = group.spawn(() => change(rows))
        val second = group.spawn(() => change(rows))
        (group.join(first), group.join(second))
    return (left, right, rows[0][0][1])

function transform(input: Text, stop: Bool) -> Result[Text, Text]:
    if stop:
        return Err(input + "!")
    return Ok(input + input)

function checked(input: Text, first: Bool, second: Bool) -> Result[Text, Text]:
    val (a, b) = with val group = tasks.scope():
        val x = group.spawn(() => transform(input, first))
        val y = group.spawn(() => transform(input, second)? + "")
        (group.join(x)?, group.join(y)?)
    return Ok(a + b)

function selective(input: Text, first: Bool, second: Bool) -> Result[Text, Text]:
    val (a, b) = with val group = tasks.scope():
        val x = group.spawn(() => transform(input, first))
        val y = group.spawn(() => transform(input, second))
        (group.join(x)?, group.join(y))
    match b:
        case Ok(value):
            return Ok(a + value)
        case Err(reason):
            return Ok(a + reason)
)LANG");
    for (unsigned invalid:{0u,2u,4u}) {
        auto malformed=m.get();
        bool found=false;
        for (auto& f:malformed.functions) if (f.name=="selective")
            for (auto& block:f.blocks) for (auto& inst:block.instructions) if (inst.op==Op::TaskGroup) {
                check(inst.joins.checked==1,"first scoped join carries the propagation bit");
                inst.joins.checked=invalid;
                found=true;
            }
        check(found,"selective join was lowered to a task group");
        reject("E_MIR",[&]{VerifiedModule::verify(std::move(malformed));});
    }
    auto text=Value::blob(Type::text(),"Привет");
    auto item=Value::tuple({big("12345678901234567890123456789012345678901234567890"),text});
    auto row=Value::list(Type::list(item.type),{item});
    auto rows=Value::list(Type::list(row.type),{row,row});
    auto twice=Value::list(row.type,{item,item});
    auto expected=Value::tuple({twice,twice,text});
    auto r=rows.resources();
    for (auto opt:{NativeOptimization::O0,NativeOptimization::O2}) {
        auto pair=JitProgram::compile(m,"pair",NativeOptions{{},opt});
        ExecutionMetrics a,b;
        check(interpret(m,"pair",{rows},{},&a)==expected && pair.execute({rows},{},&b)==expected,
              "task-local list copies and parent ownership after join");
        check(a.peak_blob_bytes==b.peak_blob_bytes && a.peak_bigint_bytes==b.peak_bigint_bytes &&
              a.peak_list_bytes==b.peak_list_bytes && a.list_work_bytes==b.list_work_bytes,
              "worker budget accounting parity");
        for (int kind=0;kind<4;++kind) {
            ExecutionLimits limits;
            if (kind==0) limits.bigint_live_bytes=3*r.bigint-1;
            if (kind==1) limits.blob_live_bytes=3*r.blob-1;
            if (kind==2) limits.list_live_bytes=3*r.list-1;
            if (kind==3) limits.list_work_bytes=2*a.list_work_bytes/3;
            reject("E_LIMIT",[&]{interpret(m,"pair",{rows},limits);});
            reject("E_LIMIT",[&]{pair.execute({rows},limits);});
            check(pair.execute({rows})==expected,"budget failure releases task-owned handles");
        }
        auto selective=JitProgram::compile(m,"selective",NativeOptions{{},opt});
        auto checked=JitProgram::compile(m,"checked",NativeOptions{{},opt});
        check(checked.entry().blob_runtime && !checked.entry().list_runtime &&
              !checked.entry().bigint_runtime,"text tasks require only the blob domain");
        for (bool first:{true,false}) for (bool second:{true,false}) {
            std::vector<Value> args{text,Value::boolean(first),Value::boolean(second)};
            auto partial=interpret(m,"selective",args);
            check(partial.bits.getZExtValue()==unsigned(first) && partial.elements[0].data==
                  (first?"Привет!":second?"ПриветПриветПривет!":"ПриветПриветПриветПривет"),
                  "only checked joins propagate managed errors");
            for (int repeat=0;repeat<3;++repeat)
                check(selective.execute(args)==partial,"optional error survives managed task cleanup");
            auto reference=interpret(m,"checked",args);
            check(reference.elements[0].data==(first || second?"Привет!":"ПриветПриветПриветПривет"),
                  "ordered task result or error");
            for (int repeat=0;repeat<3;++repeat)
                check(checked.execute(args)==reference,"task error remains alive after group cleanup");
        }
    }
}

void callback_lifetime() {
    auto normal=program(R"LANG(function call(ok: Bool) -> Text:
    ignore console.write("ping")
    assert ok
    return "done"
)LANG");
    auto process=program("ignore stdout.write_line(\"ping\")\n");
    struct Probe {
        std::unique_ptr<JitProgram> owner;
        bool standalone{},drop{},entered{},local{},worker{},mapped{},nested{};
    };
    for (bool standalone:{false,true}) {
        auto compile=[&] {
            return std::make_unique<JitProgram>(standalone?JitProgram::compile_process(process):
                                                JitProgram::compile(normal,"call"));
        };
        Probe probe{compile(),standalone};
        const syntrel_console_sink sink{&probe,[](void* user,uint32_t,const uint8_t*,uint64_t size,uint64_t* written)->int32_t {
            auto& p=*static_cast<Probe*>(user);
            *written=size;
            if (p.entered) return 0;
            p.entered=true;
            auto denied=[&] {
                try {p.owner->unload();}
                catch (const Diagnostic& d) {return d.code=="E_JIT" && std::string_view(d.what())=="cannot unload a running JIT program";}
                catch (...) {}
                return false;
            };
            p.local=denied();
            try {
                // Re-enter the same handle. The inner return must release
                // only its own lease, leaving the outer invocation live.
                const syntrel_console_sink discard{nullptr,[](void*,uint32_t,const uint8_t*,uint64_t n,uint64_t* written)->int32_t {
                    *written=n;
                    return 0;
                }};
                if (p.standalone) p.owner->execute_process({},&discard);
                else p.owner->execute({Value::boolean(true)},{},nullptr,&discard);
                p.nested=true;
                std::thread other([&]{p.worker=denied();});
                other.join();
                p.mapped=p.owner->memory().charged_bytes>0;
            } catch (...) {return 1;}
            if (p.drop) p.owner.reset();
            return 0;
        }};
        auto execute=[&] {
            if (standalone) probe.owner->execute_process({},&sink);
            else check(probe.owner->execute({Value::boolean(true)},{},nullptr,&sink)==Value::blob(Type::text(),"done"),
                       "caller receives result after callback");
        };
        execute();
        check(probe.entered && probe.local && probe.worker && probe.mapped && probe.nested,"active call rejects unload on both threads");
        if (!standalone) {
            probe.entered=false;
            reject("E_ASSERT",[&]{probe.owner->execute({Value::boolean(false)},{},nullptr,&sink);});
            check(probe.entered,"callback ran before assertion failure");
        }
        check(!probe.owner->unload().charged_bytes,"call releases its lease on return or diagnostic");
        probe.owner=compile();
        probe.drop=true;
        probe.entered=false;
        execute();
        check(!probe.owner,"callback can release the last public handle");
        if (!standalone) {
            probe.owner=compile();
            probe.entered=false;
            reject("E_ASSERT",[&]{probe.owner->execute({Value::boolean(false)},{},nullptr,&sink);});
            check(!probe.owner,"diagnostic remains available after callback releases the handle");
        }
    }
}
void lifecycle() {
    auto first=program("function calc(x: Int) -> Int:\n    return x + 1\n");
    auto second=program("function calc(x: Int) -> Int:\n    return x * 3\n");
    auto a=JitProgram::compile(first,"calc");
    auto b=JitProgram::compile(second,"calc",NativeOptions{{},NativeOptimization::O0});
    check(a.memory().charged_bytes>0 && a.memory().live_allocations>0,"mapped code measured");
    auto stable=a.memory();
    for (unsigned i=0;i<1000;++i) {
        check(a.execute({big("123")})==big("124"),"first session");
        check(b.execute({big("123")})==big("369"),"second isolated session");
    }
    check(a.memory().charged_bytes==stable.charged_bytes && a.memory().live_allocations==stable.live_allocations
          && a.memory().peak_bytes==stable.peak_bytes,"repeated executions do not accumulate code");
    auto closed=a.unload();
    check(closed.charged_bytes==0 && closed.live_allocations==0 && closed.peak_bytes==stable.peak_bytes,"explicit unload reclaims all mapped code");
    reject("E_JIT",[&]{a.execute({big("1")});},"JIT program has been unloaded");
    check(a.entry().name=="calc","metadata remains valid after unload");
    check(b.execute({big("123")})==big("369"),"unloading one isolated session cannot invalidate another");
    auto moved=std::move(b);
    reject("E_JIT",[&]{b.execute({big("1")});});
    check(moved.execute({big("123")})==big("369"),"move transfers code lifetime");
    b=std::move(moved);
    check(b.execute({big("1")})==big("3"),"move assignment transfers code lifetime");
    check(b.unload().charged_bytes==0 && b.unload().live_allocations==0,"unload idempotent");
}
void budgets() {
    auto m=program("function f() -> Int:\n    return 123456789012345678901234567890\n");
    auto baseline=JitProgram::compile(m,"f");
    auto cost=baseline.memory().peak_bytes;
    check(cost>0,"nonzero code mapping cost");
    std::cout<<"JIT sample mapped segment charge: "<<cost<<" bytes\n";
    baseline.unload();
    reject("E_LIMIT",[&]{JitProgram::compile(m,"f",{},JitLimits{0});},"JIT mapped segment budget exhausted");
    reject("E_LIMIT",[&]{JitProgram::compile(m,"f",{},JitLimits{cost-1});},"JIT mapped segment budget exhausted");
    auto exact=JitProgram::compile(m,"f",{},JitLimits{cost});
    check(exact.execute()==big("123456789012345678901234567890"),"exact mapped budget succeeds");
    check(exact.memory().peak_bytes==cost,"exact budget accounted");
    check(exact.unload().charged_bytes==0,"exact budget reclaimed");
    // No disk cache or stale executable survives multiple failed/successful
    // materializations. Check each session's explicit allocation teardown.
    for (unsigned i=0;i<32;++i) {
        reject("E_LIMIT",[&]{JitProgram::compile(m,"f",{},JitLimits{0});});
        auto jit=JitProgram::compile(m,"f",{},JitLimits{cost});
        check(jit.execute()==big("123456789012345678901234567890"),"fresh session after failed materialization");
        auto stats=jit.unload();
        check(stats.charged_bytes==0 && stats.live_allocations==0,"repeated session release");
    }
    reject("E_TARGET",[&]{JitProgram::compile(m,"f",NativeOptions{"wasm32-unknown-unknown"});});
    reject("E_FUNCTION",[&]{JitProgram::compile(m,"missing");});
}
void errors_and_snapshots() {
    auto m=program("function f(x: Int, y: Int) -> Int:\n    return x // y\n");
    auto jit=JitProgram::compile(m,"f");
    reject("E_DIVIDE_ZERO",[&]{jit.execute({big("5"),big("0")});});
    reject("E_LIMIT",[&]{jit.execute({big("5"),big("2")},ExecutionLimits{0,32});});
    reject("E_LIMIT",[&]{jit.execute({},ExecutionLimits{1000,0});},"call depth limit exceeded");
    reject("E_LIMIT",[&]{jit.execute({},ExecutionLimits{1000,32,maximum_bigint_bits+1,100});},
           "arbitrary Int bit budget exceeds implementation ceiling");
    reject("E_ARGUMENT",[&]{jit.execute({big("5")});});
    reject("E_LIMIT",[&]{jit.execute({big("5"),big("2")},ExecutionLimits{1000,32,65536,16});},
           "arbitrary Int live payload budget exhausted");
    check(jit.execute({big("-5"),big("2")})==big("-3"),"critical failures do not poison JIT session");
    CompilerSession session;
    auto first=frontend::parse("function f() -> Int:\n    return 7\n","edit.lsyn");
    auto original=session.compile(first);
    auto before=JitProgram::compile(original.module,"f");
    auto edited=frontend::parse("function f() -> Int:\n    return 8\n","edit.lsyn");
    auto next=session.compile(edited);
    auto after=JitProgram::compile(next.module,"f");
    check(before.execute()==big("7") && after.execute()==big("8"),"old and new compilation snapshots independent");
    before.unload();
    check(after.execute()==big("8"),"new snapshot remains executable after old release");
}
void dynamic_lists() {
    const auto m=program(R"LANG(
function updates() -> (List[UInt[8]], List[UInt[8]]):
    var xs: List[UInt[8]] = []
    val suffix: List[UInt[8]] = [42]
    for i in range(0, 4096):
        xs += suffix
    val before = xs
    for i in range(0, 4096):
        xs[i] = 9
    return (before, xs)

function summaries() -> List[Text]:
    var xs = ["longest", "mid"]
    xs[0] = "x"
    for i in range(0, 180):
        xs.append("a")
        xs[0] = "b"
    xs += ["hello", "z"]
    xs[1] = "c"
    xs[182] = "ok"
    return xs

function grow() -> List[UInt[8]]:
    var xs: List[UInt[8]] = []
    for i in range(0, 4096):
        xs.append(42)
    return xs

function detach() -> (List[UInt[8]], List[UInt[8]]):
    var xs: List[UInt[8]] = [7]
    val saved = xs
    for i in range(0, 4096):
        xs.append(42)
    return (saved, xs)

function extend_copy(borrow input: List[UInt[8]]) -> List[UInt[8]]:
    var xs = input
    for i in range(0, 4096):
        xs.append(42)
    return xs

function relay(xs: List[UInt[8]]) -> List[UInt[8]]:
    return xs

function task_snapshot() -> (List[UInt[8]], List[UInt[8]]):
    var xs: List[UInt[8]] = [7]
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => relay(xs))
        val second = group.spawn(() => relay(xs))
        (group.join(first), group.join(second))
    xs.append(42)
    assert a == b
    return (a, xs)

function snapshots() -> (List[Int], List[Int]):
    var xs = [1]
    val before = xs
    for i in range(2, 6):
        xs.append(i)
    return (before, xs)

function records() -> List[(Int, Text)]:
    var xs: List[(Int, Text)] = []
    for i in range(0, 17):
        xs.append((i, "abc"))
    return xs

function view_sum(xs: List[Int]) -> Int:
    var total = 0
    match xs:
        case [_, *rest, _]:
            for x in rest:
                total += x
        case _:
            pass
    return total

function nested_sum(xs: List[Int]) -> Int:
    var total = 0
    match xs:
        case [_, *rest]:
            match rest:
                case [*middle, _]:
                    for value in middle:
                        total += value
                case _:
                    pass
        case _:
            pass
    return total

function reverse_pairs(xs: Array[(Int, Text), 2]) -> List[(Int, Text)]:
    return xs[::-1]

function array_zero(xs: Array[Array[UInt[8], 0], 2]) -> List[Array[UInt[8], 0]]:
    return xs[:]

function copy_rest(xs: List[Int]) -> List[Int]:
    return match xs:
        case [_, *rest, _]:
            rest.to_list()
        case _:
            []

function echo(value: List[(Int, Text)]) -> List[(Int, Text)]:
    return value

function edit(values: List[Int], i: Int) -> (List[Int], List[Int], Bool):
    var copy = values
    copy[i] += 3
    copy.append(9)
    return (copy, values, copy != values)

function compare_options(a: Option[List[Text]], b: Option[List[Text]]) -> Bool:
    return a == b

function checked_slice(a: List[UInt[8]], step: Int) -> Result[List[UInt[8]], SequenceError]:
    return a.try_slice(0, 1, step)

function zero_slot(a: List[Array[UInt[8], 0]]) -> List[Array[UInt[8], 0]]:
    var copy = a
    copy.append(a[0 as UInt[8]])
    return copy[::-1 as Int[8]]

function erased(a: Array[List[Int], 0]) -> Array[List[Int], 0]:
    return a

function fixed() -> UInt[8]:
    return 7
)LANG");
    auto text=[](std::string data){return Value::blob(Type::text(),std::move(data));};
    auto mixed_type=Type::list(Type::tuple({Type::big_integer(),Type::text()}));
    auto mixed=Value::list(mixed_type,{Value::tuple({big("123"),text("é")}),Value::tuple({big("-1"),text("")})});
    auto ints=Type::list(Type::big_integer());
    auto values=Value::list(ints,{big("10"),big("20")});
    const auto strlist=Type::list(Type::text()),option=Type::option(strlist);
    auto none=Value::variant(option,0,{});
    auto some=Value::variant(option,1,{Value::list(strlist,{text("abc")})});
    auto octets=Value::list(Type::list(Type::natural(8)),{Value::integer(Type::natural(8),llvm::APInt(8,42))});
    auto zero_array=Type::array(Type::natural(8),0);
    auto zeroes=Value::list(Type::list(zero_array),{Value::array(zero_array,{})});
    ExecutionLimits small;
    small.bigint_live_bytes=4096;small.blob_live_bytes=4096;small.list_live_bytes=16384;small.list_elements=32;
    for (auto opt:{NativeOptimization::O0,NativeOptimization::O2}) {
        auto execute=[&](JitProgram& jit,const std::vector<Value>& args,ExecutionLimits limits=ExecutionLimits{}) {
            ExecutionMetrics interpreted,native;
            auto expected=interpret(m,jit.entry().name,args,limits,&interpreted);
            auto actual=jit.execute(args,limits,&native);
            check(actual==expected,"List JIT value parity");
            check(native.peak_bigint_bytes==interpreted.peak_bigint_bytes &&
                  native.peak_blob_bytes==interpreted.peak_blob_bytes &&
                  native.peak_list_bytes==interpreted.peak_list_bytes &&
                  native.list_work_bytes==interpreted.list_work_bytes,"List JIT metric parity");
            return actual;
        };
        auto updates=JitProgram::compile(m,"updates",NativeOptions{{},opt});
        ExecutionLimits writes;
        const auto byte=Type::natural(8);
        const auto full=list_base_charge(byte,4096);
        // Construct suffix and empty list, concatenate 4096 bytes, then
        // detach once and update 4095 individual slots.
        writes.list_work_bytes=list_base_charge(byte,1)+full+full+4095*33;
        auto pair_of_lists=execute(updates,{},writes);
        check(pair_of_lists.elements[0].items()[4095].bits.getZExtValue()==42 &&
              pair_of_lists.elements[1].items()[4095].bits.getZExtValue()==9,"linear update cost with a snapshot");
        --writes.list_work_bytes;
        reject("E_LIMIT",[&]{interpret(m,"updates",{},writes);});
        reject("E_LIMIT",[&]{updates.execute({},writes);});
        auto summaries=JitProgram::compile(m,"summaries",NativeOptions{{},opt});
        auto changed=execute(summaries,{});
        auto direct=interpret(m,"summaries",{});
        auto measured=direct.resources(),decoded=changed.resources();
        check(measured.max_blob==2 && measured.max_list==184 && measured.wire_bytes==decoded.wire_bytes &&
              measured.blob==decoded.blob && measured.list==decoded.list,"updated text maxima and encoded size");
        auto grow=JitProgram::compile(m,"grow",NativeOptions{{},opt});
        ExecutionLimits linear;
        linear.list_live_bytes=linear.list_work_bytes=list_base_charge(Type::natural(8),4096);
        check(execute(grow,{},linear).items().size()==4096,"exclusive append fits exact linear budget");
        --linear.list_work_bytes;
        reject("E_LIMIT",[&]{interpret(m,"grow",{},linear);});
        reject("E_LIMIT",[&]{grow.execute({},linear);});
        auto detach=JitProgram::compile(m,"detach",NativeOptions{{},opt});
        ExecutionLimits shared;
        auto initial=list_base_charge(Type::natural(8),1);
        auto grown=list_base_charge(Type::natural(8),4097);
        shared.list_work_bytes=initial+grown;
        auto separated=execute(detach,{},shared);
        check(separated.elements[0]==Value::list(octets.type,{Value::integer(Type::natural(8),llvm::APInt(8,7))}) &&
              separated.elements[1].items().size()==4097,"one detach followed by exclusive growth");
        --shared.list_work_bytes;
        reject("E_LIMIT",[&]{interpret(m,"detach",{},shared);});
        reject("E_LIMIT",[&]{detach.execute({},shared);});
        auto extend=JitProgram::compile(m,"extend_copy",NativeOptions{{},opt});
        shared.list_work_bytes=grown;
        check(execute(extend,{octets},shared).items().size()==4097 && octets.items().size()==1,
              "borrowed parameter remains unchanged while its local copy grows");
        auto task_snapshot=JitProgram::compile(m,"task_snapshot",NativeOptions{{},opt});
        check(execute(task_snapshot,{}).elements[0].items().size()==1,"task snapshots preserve list contents");
        auto records=JitProgram::compile(m,"records",NativeOptions{{},opt});
        check(execute(records,{},small).items()[16].elements[1].data=="abc","append retains managed children");
        auto snapshots=JitProgram::compile(m,"snapshots",NativeOptions{{},opt});
        auto pair=execute(snapshots,{},small);
        check(pair.elements[0].items().size()==1 && pair.elements[1].items().size()==5,"append preserves snapshot across loop");
        auto view=JitProgram::compile(m,"view_sum",NativeOptions{{},opt});
        auto copy=JitProgram::compile(m,"copy_rest",NativeOptions{{},opt});
        auto sequence=Value::list(ints,{big("1"),big("2"),big("4"),big("8")});
        auto tight=small;
        tight.list_live_bytes=sequence.resources().list;
        check(execute(view,{sequence},tight)==big("6"),"borrowed iteration fits one input list");
        auto nested=JitProgram::compile(m,"nested_sum",NativeOptions{{},opt});
        check(execute(nested,{sequence},tight)==big("6"),"nested range iteration fits one input list");
        auto reverse=JitProgram::compile(m,"reverse_pairs",NativeOptions{{},opt});
        auto pairs=Value::array(Type::array(mixed_type.sequence_element(),2),{mixed.items()[1],mixed.items()[0]});
        auto only_output=small;
        only_output.list_live_bytes=mixed.resources().list;
        check(execute(reverse,{pairs},only_output)==mixed,"array slice materializes only its selected list");
        only_output.list_elements=1;
        reject("E_LIMIT",[&]{interpret(m,"reverse_pairs",{pairs},only_output);});
        reject("E_LIMIT",[&]{reverse.execute({pairs},only_output);});
        auto array_zero=JitProgram::compile(m,"array_zero",NativeOptions{{},opt});
        auto two=Value::array(Type::array(zero_array,2),{zeroes.items()[0],zeroes.items()[0]});
        check(execute(array_zero,{two},small).items().size()==2,"array slice preserves zero-sized elements");
        reject("E_LIMIT",[&]{interpret(m,"copy_rest",{sequence},tight);});
        reject("E_LIMIT",[&]{copy.execute({sequence},tight);});
        check(execute(copy,{sequence},small)==Value::list(ints,{big("2"),big("4")}),"explicit range materialization");
        auto echo=JitProgram::compile(m,"echo",NativeOptions{{},opt});
        check(echo.entry().list_runtime && echo.entry().bigint_runtime && echo.entry().blob_runtime,"nested materialization runtime inventory");
        auto stable=echo.memory();
        for (unsigned i=0;i<100;++i) check(execute(echo,{mixed},small)==mixed,"stable repeated mixed input");
        auto r=mixed.resources();
        auto exact=small;exact.list_live_bytes=r.list;exact.bigint_live_bytes=r.bigint;exact.blob_live_bytes=r.blob;
        check(execute(echo,{mixed},exact)==mixed,"adopt without double charge");
        auto limit=exact;limit.list_elements=1;limit.bigint_bits=0;limit.blob_bytes=0;
        ExecutionMetrics failure;
        reject("E_LIMIT",[&]{echo.execute({mixed},limit,&failure);},"List exceeds element budget");
        check(!failure.peak_bigint_bytes && !failure.peak_blob_bytes && !failure.peak_list_bytes,"failed prescan leaves accounts zero");
        limit=exact;limit.bigint_live_bytes=r.bigint-1;
        reject("E_LIMIT",[&]{echo.execute({mixed},limit,&failure);},"arbitrary Int live payload budget exhausted");
        check(!failure.peak_bigint_bytes && !failure.peak_blob_bytes && !failure.peak_list_bytes,"no partial failed input materialization");
        check(echo.memory().charged_bytes==stable.charged_bytes,"no persistent storage from repeated list execution");
        check(echo.unload().charged_bytes==0,"List JIT unload");
        auto edit=JitProgram::compile(m,"edit",NativeOptions{{},opt});
        check(execute(edit,{values,big("1")},small).str()=="([10, 23, 9], [10, 20], true)","list alias remains unchanged");
        reject("E_INDEX",[&]{edit.execute({values,big("-1")},small);});
        limit=small;limit.list_work_bytes=0;
        reject("E_LIMIT",[&]{edit.execute({values,big("1")},limit,&failure);},"List work budget exhausted");
        check(!failure.list_work_bytes,"failed materialization consumes no partial work");
        execute(edit,{values,big("0")},small);
        auto cmp=JitProgram::compile(m,"compare_options",NativeOptions{{},opt});
        limit=small;limit.list_work_bytes=0;
        check(execute(cmp,{none,none},limit)==Value::boolean(true),"inactive List leaves are null and uncharged");
        check(execute(cmp,{some,none},small)==Value::boolean(false),"different active variants");
        check(execute(cmp,{some,some},small)==Value::boolean(true),"active List equality");
        reject("E_LIMIT",[&]{cmp.execute({some,some},limit);},"List work budget exhausted");
        auto slice=JitProgram::compile(m,"checked_slice",NativeOptions{{},opt});
        check(execute(slice,{octets,big("0")},limit).bits.getZExtValue()==1,"slice domain error stays typed Result");
        reject("E_LIMIT",[&]{slice.execute({octets,big("1")},limit);},"List work budget exhausted");
        execute(slice,{octets,big("1")},small);
        auto zero=JitProgram::compile(m,"zero_slot",NativeOptions{{},opt});
        check(zero.entry().list_runtime && !zero.entry().bigint_runtime && !zero.entry().blob_runtime,"zero-size element has no child runtimes");
        check(execute(zero,{zeroes},small).items().size()==2,"zero-size typed slot storage");
        auto erased=JitProgram::compile(m,"erased",NativeOptions{{},opt});
        check(!erased.entry().list_runtime && !erased.entry().bigint_runtime &&
            execute(erased,{Value::array(Type::array(ints,0),{})},small).elements.empty(),"zero extent erases reachable storage runtime");
        auto fixed=JitProgram::compile(m,"fixed",NativeOptions{{},opt});
        check(!fixed.entry().list_runtime && !fixed.entry().bigint_runtime && !fixed.entry().blob_runtime,"unreachable List code not linked");
    }
    // Direct MIR List constant, including shared nested backing. No work
    // charge and no double-charged temporary register occurrences.
    Span span{"list.constant",4,8};
    auto literal=Value::list(Type::list(mixed_type),{mixed,mixed});
    Function f{"constant",{},literal.type,{{{},{{{0,literal.type},Op::Constant,{},literal,{},span}},
        {ExitKind::Return,0,{},span}}},span};
    auto direct=VerifiedModule::verify({{f}});
    auto res=literal.resources();
    auto exact=small;exact.bigint_live_bytes=res.bigint;exact.blob_live_bytes=res.blob;exact.list_live_bytes=res.list;exact.list_work_bytes=0;
    for (auto opt:{NativeOptimization::O0,NativeOptimization::O2}) {
        auto compiled=JitProgram::compile(direct,"constant",NativeOptions{{},opt});
        ExecutionMetrics expected,actual;
        check(compiled.execute({},exact,&actual)==interpret(direct,"constant",{},exact,&expected),"nested MIR constant parity");
        check(actual.peak_bigint_bytes==expected.peak_bigint_bytes && actual.peak_blob_bytes==expected.peak_blob_bytes &&
            actual.peak_list_bytes==expected.peak_list_bytes && !actual.list_work_bytes,"constant adopted with exact live budget");
        auto fail=exact;fail.list_live_bytes=res.list-1;
        reject("E_LIMIT",[&]{compiled.execute({},fail,&actual);},"List live payload budget exhausted");
        check(!actual.peak_bigint_bytes && !actual.peak_blob_bytes && !actual.peak_list_bytes,"constant preflight before child allocation");
    }
}

void shared_identity() {
    auto m=program(R"LANG(function keep[T](share x: Shared[T]) -> Shared[T]:
    return x
function scalar() -> Bool:
    val a: Shared[UInt[8]] = Shared(3)
    val b = keep(share a)
    return a == b and a != Shared::[UInt[8]](3)
function mixed() -> (Bool, Bool, Int, Text):
    val a = Shared((42, ["ab", "cd"]))
    val b = keep(share a)
    val c = Shared(a.get())
    val x = [a, b]
    val y = [b, c]
    val payload = b.get()
    return (x != y, x[0] == x[1], payload[0], payload[1][1])
function nested() -> Bool:
    val a = Shared(true)
    val b = Shared(a)
    return b.get() == a and b != Shared(a)
)LANG");
    for (auto opt:{NativeOptimization::O0,NativeOptimization::O2}) {
        for (auto name:{"scalar","mixed","nested"}) {
            auto jit=JitProgram::compile(m,name,NativeOptions{{},opt});
            auto limits=ExecutionLimits{};
            if (std::string_view(name)!="mixed") {limits.list_elements=0;limits.list_work_bytes=0;}
            ExecutionMetrics expected,actual;
            auto reference=interpret(m,name,{},limits,&expected);
            check(jit.execute({},limits,&actual)==reference,"Shared interpreter/JIT value parity");
            check(expected.peak_bigint_bytes==actual.peak_bigint_bytes && expected.peak_blob_bytes==actual.peak_blob_bytes &&
                expected.peak_list_bytes==actual.peak_list_bytes && expected.list_work_bytes==actual.list_work_bytes,
                "Shared interpreter/JIT resource parity");
            check(jit.entry().list_runtime,"Shared links typed slot runtime");
            if (std::string_view(name)!="mixed")
                check(!jit.entry().bigint_runtime && !jit.entry().blob_runtime && !actual.list_work_bytes,"scalar identity does not traverse or add runtime domains");
            limits.list_live_bytes=expected.peak_list_bytes;
            check(jit.execute({},limits)==reference,"Shared exact budget");
            --limits.list_live_bytes;
            reject("E_LIMIT",[&]{jit.execute({},limits);});
            reject("E_LIMIT",[&]{interpret(m,name,{},limits);});
            auto stable=jit.memory();
            for (int i=0;i<10;++i) check(jit.execute({})==reference,"repeat identity allocation");
            check(jit.memory().charged_bytes==stable.charged_bytes,"no persistent storage after Shared execution");
            check(jit.unload().charged_bytes==0,"unload code");
        }
    }
}

void callable_values() {
    auto m=program(R"LANG(type Callback = (borrow List[(Int, Text)]) -> (Int, Text) effects []
function first(borrow xs: List[(Int, Text)]) -> (Int, Text):
    effects []
    return xs[0]
function last(borrow xs: List[(Int, Text)]) -> (Int, Text):
    effects []
    return xs[1]
function pick(flag: Bool) -> Callback:
    if flag:
        return first
    return last
function invoke(cb: Callback, borrow xs: List[(Int, Text)]) -> (Int, Text):
    effects []
    return cb(xs)
function main(flag: Bool, xs: List[(Int, Text)]) -> (Int, Text):
    val callbacks: List[Callback] = [pick(flag), last]
    val some: Option[Callback] = Some(callbacks[0])
    match some:
        case Some(cb):
            return invoke(cb, xs)
        case None:
            return (0, "")
function echo(x: Text) -> Text:
    effects []
    return x
function echo_second(x: Text) -> Text:
    effects []
    return x
function copied(flag: Bool, x: Text) -> Text:
    var cb = echo
    if flag:
        cb = echo_second
    return cb(x)
function fixed(x: UInt[8]) -> UInt[8]:
    effects []
    return x + 1
function scalar(x: UInt[8]) -> UInt[8]:
    val cb = fixed
    return x |> cb
function inc(inout x: Int):
    effects [mutate]
    x += 1
function dec(inout x: Int):
    effects [mutate]
    x -= 1
function select(inout cb: (inout Int) -> Unit effects [mutate]) -> Int:
    cb = dec
    return 0
function write() -> Int:
    var cb = inc
    var values = [10]
    values[select(inout cb)] |> inout cb
    return values[0]
function take_value(take x: Text) -> Text:
    effects []
    return x
function moved(x: Text) -> Text:
    val cb = take_value
    return cb(take x)
)LANG");
    auto row1=Value::tuple({big("18446744073709551616"),Value::blob(Type::text(),"abc")});
    auto row2=Value::tuple({big("-7"),Value::blob(Type::text(),"é😀")});
    auto input=Value::list(Type::list(row1.type),{row1,row2});
    for (auto opt:{NativeOptimization::O0,NativeOptimization::O2}) {
        auto jit=JitProgram::compile(m,"main",NativeOptions{{},opt});
        check(jit.entry().list_runtime && jit.entry().bigint_runtime && jit.entry().blob_runtime,"inventory includes indirectly reached mixed targets");
        auto stable=jit.memory();
        for (auto flag:{true,false}) {
            const auto args=std::vector<Value>{Value::boolean(flag),input};
            ExecutionMetrics expected,actual;
            auto value=interpret(m,"main",args,{},&expected);
            check(jit.execute(args,{},&actual)==value && value==(flag?row1:row2),"dynamic selection and mixed aggregate call parity");
            check(expected.peak_bigint_bytes==actual.peak_bigint_bytes && expected.peak_blob_bytes==actual.peak_blob_bytes &&
                expected.peak_list_bytes==actual.peak_list_bytes && expected.list_work_bytes==actual.list_work_bytes,"indirect call ownership metric parity");
            auto exact=ExecutionLimits{};exact.bigint_live_bytes=expected.peak_bigint_bytes;exact.blob_live_bytes=expected.peak_blob_bytes;
            exact.list_live_bytes=expected.peak_list_bytes;exact.list_work_bytes=expected.list_work_bytes;
            check(jit.execute(args,exact)==value,"exact mixed indirect call budget");
            for (int i=0;i<10;++i) check(jit.execute(args)==value,"repeat callable through aggregate");
        }
        check(jit.memory().charged_bytes==stable.charged_bytes && jit.unload().charged_bytes==0,"no retained invocation resources");
        auto copied=JitProgram::compile(m,"copied",NativeOptions{{},opt});
        auto text=Value::blob(Type::text(),"abc");
        auto tight=ExecutionLimits{};tight.blob_live_bytes=3;
        auto where=[&](const std::function<void()>& call) {
            try {call();throw std::runtime_error("expected live limit");}
            catch (const Diagnostic& d) {check(d.code=="E_LIMIT","indirect acquire resource limit");return d.span;}
        };
        for (bool flag:{false,true}) {
            std::vector<Value> args{Value::boolean(flag),text};
            check(where([&]{interpret(m,"copied",args,tight);})==where([&]{copied.execute(args,tight);}),
                "indirect acquisition diagnostic identifies selected actual callee");
        }
        auto fixed=JitProgram::compile(m,"scalar",NativeOptions{{},opt});
        check(!fixed.entry().bigint_runtime && !fixed.entry().blob_runtime && !fixed.entry().list_runtime,
            "fixed indirect call introduces no dynamic payload runtime");
        auto one=Value::integer(Type::natural(8),llvm::APInt(8,1));
        check(fixed.execute({one})==interpret(m,"scalar",{one}),"fixed indirect ABI");
        auto write=JitProgram::compile(m,"write",NativeOptions{{},opt});
        check(write.execute({}).str()=="9" && write.execute({})==interpret(m,"write"),"indirect inout pipe snapshots target after source preparation");
        auto moved=JitProgram::compile(m,"moved",NativeOptions{{},opt});
        ExecutionMetrics a,b;
        check(moved.execute({text},{},&a)==interpret(m,"moved",{text},{},&b) && a.peak_blob_bytes==b.peak_blob_bytes,
            "indirect take retains ordinary physical transfer accounting");
    }
}

void closures() {
    auto m=program(R"LANG(type Fn = (Int) -> (Int, Text) effects []
type Thunk = () -> Int effects []
function make(borrow text: Text, amount: Int) -> Fn:
    effects []
    return x => (x + amount, text)
function main(text: Text, amount: Int, flag: Bool) -> (Int, Text):
    val first = make(text, amount)
    val second: Fn = x => first(x + 1)
    val callbacks: List[Fn] = [first, second]
    val selected = callbacks[0]
    val holder = Shared(selected)
    val wrapped: (Int) -> (Int, Text) effects [identity] = holder.get()
    if flag:
        return wrapped(2)
    return callbacks[1](2)
function scalar(x: UInt[8]) -> UInt[8]:
    val cb: (UInt[8]) -> UInt[8] effects [] = y => y + 1
    return cb(x)
function pipe(x: UInt[8]) -> UInt[8]:
    val offset: UInt[8] = 3
    return x |> (y => y + offset)
function base() -> Int:
    effects []
    return 1
function chain(n: Int) -> Int:
    effects []
    var cb: Thunk = base
    for i in range(0, n):
        val previous = cb
        cb = () => previous()
    return 0
)LANG");
    auto text=Value::blob(Type::text(),"é😀");
    auto amount=big("18446744073709551616");
    for (auto opt:{NativeOptimization::O0,NativeOptimization::O2}) {
        auto jit=JitProgram::compile(m,"main",NativeOptions{{},opt});
        check(jit.entry().list_runtime && jit.entry().bigint_runtime && jit.entry().blob_runtime,"closure environment reachable resource inventory");
        auto stable=jit.memory();
        for (auto flag:{false,true}) {
            std::vector<Value> args{text,amount,Value::boolean(flag)};
            ExecutionMetrics expected,actual;
            auto value=interpret(m,"main",args,{},&expected);
            check(jit.execute(args,{},&actual)==value && value.elements[1]==text,"escaping captured blob and BigInt ownership");
            check(expected.peak_bigint_bytes==actual.peak_bigint_bytes && expected.peak_blob_bytes==actual.peak_blob_bytes &&
                expected.peak_list_bytes==actual.peak_list_bytes && expected.list_work_bytes==actual.list_work_bytes,
                "closure clone and widening metrics parity");
            auto exact=ExecutionLimits{};exact.bigint_live_bytes=expected.peak_bigint_bytes;exact.blob_live_bytes=expected.peak_blob_bytes;
            exact.list_live_bytes=expected.peak_list_bytes;exact.list_work_bytes=expected.list_work_bytes;
            check(jit.execute(args,exact)==value,"closure exact live/work budget");
            --exact.list_live_bytes;
            reject("E_LIMIT",[&]{jit.execute(args,exact);});
            reject("E_LIMIT",[&]{interpret(m,"main",args,exact);});
            for (int i=0;i<10;++i) check(jit.execute(args)==value,"repeat escaping closure with mixed payload");
        }
        check(jit.memory().charged_bytes==stable.charged_bytes && jit.unload().charged_bytes==0,"closure execution retains no invocation storage");
        for (auto name:{"scalar","pipe"}) {
            auto compiled=JitProgram::compile(m,name,NativeOptions{{},opt});
            check(!compiled.entry().list_runtime && !compiled.entry().bigint_runtime && !compiled.entry().blob_runtime,
                "noncapturing lambda or immediate pipeline avoids environment runtime");
            auto x=Value::integer(Type::natural(8),llvm::APInt(8,7));
            check(compiled.execute({x})==interpret(m,name,{x}),"fixed lambda parity");
        }
        auto chain=JitProgram::compile(m,"chain",NativeOptions{{},opt});
        ExecutionMetrics a,b;
        check(chain.execute({big("4096")},{},&a)==interpret(m,"chain",{big("4096")},{},&b) &&
              a.peak_bigint_bytes==b.peak_bigint_bytes && a.peak_list_bytes==b.peak_list_bytes && a.list_work_bytes==0,
              "deep closure release and accounting");
    }
}

}
int main() {
    try {
        profiled_process(); test_outcomes(); callback_lifetime(); lifecycle(); local_releases(); exact_results(); managed_tasks(); budgets(); errors_and_snapshots(); dynamic_lists(); shared_identity(); callable_values(); closures();
        std::cout<<"JIT lifetime and budgets: "<<checks<<" checks, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr<<"FAILED: "<<e.what()<<'\n';
        return 1;
    }
}
