"""Static live charges across joins, loops and calls match the execution engines."""
from itertools import product
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
lesson = Path(__file__).resolve().parents[2] / "docs/tutorial/examples/live_branches.lsyn"
program = lesson.read_text()


def run(*args, fail=False):
    result = subprocess.run([cli, *args], text=True, capture_output=True, timeout=15)
    assert result.returncode == int(fail), result
    if fail:
        assert "E_LIMIT" in result.stderr, result
    return result.stderr


with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "main.lsyn"

    def exact(text, peak):
        source.write_text(text)
        report = run("check", "--data-cost", source)
        assert f"entry peak live if completed: {peak} logical bytes" in report, report
        assert "possible path" not in report, report
        for mode in ("start", "start-jit"):
            actual = run(mode, "--data-cost", source)
            assert f"peak live: {peak}" in actual, actual

    def denied(limit, request, site):
        plan = run("check", "--data-cost", "--blob-live-bytes", str(limit), source)
        assert request in plan and site in plan.splitlines()[1], plan
        for mode in ("start", "start-jit"):
            message = run(mode, "--blob-live-bytes", str(limit), source, fail=True)
            assert site in message, message
            if mode == "start":
                assert request in message, message
        return plan

    exact(program, "List 0, Text/Bytes 14, Int 0")
    plan = denied(13, "needs 4 logical bytes, 10 charged, 3 remaining", "main.lsyn:7:19")
    assert "still live (8 logical bytes), next read" in plan and "main.lsyn:8:8" in plan, plan
    exact(program.replace("if flag:", "if not flag:"), "List 0, Text/Bytes 26, Int 0")
    denied(25, "needs 12 logical bytes, 14 charged, 11 remaining", "main.lsyn:7:19")

    # The untracked predicate allows either value to enter the join.
    unknown = program.replace("kept.byte_length()", "kept.scalar_length()", 1)
    source.write_text(unknown)
    report = run("check", "--data-cost", source)
    assert "entry peak live upper bounds if completed: List 0, Text/Bytes 26, Int 0" in report, report
    assert "possible path through false branch" in report and "main.lsyn:3:15" in report, report
    plan = run("check", "--data-cost", "--blob-live-bytes", "20", source)
    assert "possible path through false branch" in plan and "needs 12 logical bytes" in plan, plan
    run("start", "--blob-live-bytes", "20", source)
    source.write_text(unknown.replace("scalar_length() == 8", "scalar_length() == 9"))
    denied(20, "needs 12 logical bytes, 14 charged, 6 remaining", "main.lsyn:7:19")

    # Two arguments referring to the same departing register are charged together.
    alias = """val kept = "12345678"
val other = if kept.byte_length() == 8:
    kept
else:
    "no"
assert kept == other
"""
    exact(alias, "List 0, Text/Bytes 16, Int 0")
    assert "interpreter block transfer" in denied(15, "needs 16 logical bytes, 0 charged", "main.lsyn:2:1")
    exact("""val items = if true:
    [1,2]
else:
    [1,2,3,4,5]
assert items.length() == 2
""", "List 96, Text/Bytes 0, Int 32")

    # Repeated block entries use the current payload and counter.
    cycle = """var n: UInt[64] = 0
var text = "a"
while n < 3:
    text = text + "x"
    n += 1
assert text.byte_length() == 4
"""
    exact(cycle, "List 0, Text/Bytes 8, Int 0")
    assert "block visit 3" in denied(7, "needs 4 logical bytes, 4 charged", "main.lsyn:4:17")
    loop = lesson.with_name("live_loops.lsyn").read_text()
    exact(loop, "List 0, Text/Bytes 10, Int 64")
    assert "block visit 4" in denied(9, "needs 5 logical bytes, 5 charged", "main.lsyn:3:17")
    for cap in (31, 39, 47, 55, 63):
        args = ("--bigint-live-bytes", str(cap), source)
        plan = run("check", "--data-cost", *args)
        detail = re.search(r"needs .*? logical bytes, .*? charged, .*? remaining", plan)
        assert detail, plan
        assert detail[0] in run("start", *args, fail=True), plan
        run("start-jit", *args, fail=True)
    for bounds, count, peak in [("0", 0, 48), ("1", 1, 64), ("1, 10, 3", 3, 88), ("7, 0, -2", 4, 88)]:
        exact(loop.replace("range(4)", f"range({bounds})").replace("== 5", f"== {count + 1}"),
              f"List 0, Text/Bytes {2 * (count + 1) if count else 1}, Int {peak}")
    exact("""var xs = [1]
for i in range(3):
    xs.append(i)
assert xs.length() == 4
""", "List 160, Text/Bytes 0, Int 88")

    # Unsupported calls, repeated unknown choices and long paths retain a prefix only.
    long_loop = loop.replace("range(4)", "range(10000000)")
    unknown_loop = cycle.replace("n < 3", "text.scalar_length() < 4")
    diamonds = 'var text = "a"\n' + ('text = if text.scalar_length() == 1:\n    "b"\nelse:\n    "c"\n' * 24)
    call = """function example() -> Text:
    return "a"

val text = if true:
    example()
else:
    "b"
assert text.byte_length() == 1
"""
    exact(call, "List 0, Text/Bytes 1, Int 0")
    nested = lesson.with_name("live_calls.lsyn").read_text()
    exact(nested, "List 0, Text/Bytes 15, Int 0")
    plan = denied(12, "needs 5 logical bytes, 8 charged, 4 remaining", "main.lsyn:2:23")
    assert plan.count("live data call site") == 2, plan
    assert plan.index("main.lsyn:5:12") < plan.index("main.lsyn:8:14"), plan
    # Two domains can peak at one update. Print its call chain once.
    source.write_text(lesson.with_name("data_cost_owner.lsyn").read_text())
    plan = run("check", "--data-cost", source)
    assert "Int, List peak:" in plan and plan.count("live data call site") == 1, plan

    exact("""function pair(borrow a: Text, borrow b: Text) -> Text:
    return a + b
val a = "abcd"
assert pair(a,a).byte_length() == 8
""", "List 0, Text/Bytes 12, Int 0")
    exact("""function identity(borrow a: Text) -> Text:
    return a
val a = "abcd"
assert identity(a).byte_length() == 4
""", "List 0, Text/Bytes 8, Int 0")
    for mode, keep, peak in [("", True, 14), ("borrow ", True, 10), ("take ", False, 10), ("", False, 10)]:
        argument = "take a" if mode == "take " else "a"
        program = f"""function wrap({mode}a: Text) -> Text:
    return a + "!"
val a = "abcd"
assert wrap({argument}).byte_length() == 5
"""
        if keep:
            program += "assert a.byte_length() == 4\n"
        exact(program, f"List 0, Text/Bytes {peak}, Int 0")
    for outer, inner, keep in product(["", "borrow ", "take "], ["", "borrow ", "take "], [False, True]):
        if (outer == "take " and keep) or (outer == "borrow " and inner == "take "):
            continue
        program = nested.replace("borrow text", inner + "text").replace("borrow name", outer + "name")
        if outer == "take ":
            program = program.replace("label(name)", "label(take name)")
        if inner == "take ":
            program = program.replace("frame(name)", "frame(take name)")
        if not keep:
            program = program.split("assert name ==")[0]
        source.write_text(program)
        reports = [run(mode, "--data-cost", source) for mode in ("check", "start", "start-jit")]
        peaks = [re.search(r"peak live(?: if completed)?: List 0, Text/Bytes (\d+), Int 0", r) for r in reports]
        assert all(peaks) and len({peak[1] for peak in peaks}) == 1, (program, reports)

    exact("""function add_one(inout a: List[Int]):
    a.append(2)
var a = [1]
add_one(inout a)
assert a.length() == 2
""", "List 192, Text/Bytes 0, Int 32")
    exact("""function grow(borrow a: Text, n: UInt[64]) -> Text:
    var text = a
    for i in range(n):
        text = text + "!"
    return text
val a = "abcd"
assert grow(a,3).byte_length() == 7
""", "List 0, Text/Bytes 18, Int 0")
    # The environment owns its captures. Hidden arguments borrow them on invocation.
    closure = lesson.with_name("live_closures.lsyn").read_text()
    exact(closure, "List 96, Text/Bytes 12, Int 0")
    trace = denied(11, "needs 6 logical bytes, 6 charged", "main.lsyn:5:57")
    assert trace.count("live data call site") == 2, trace
    for mode in ("check", "start", "start-jit"):
        report = run(mode, "--data-cost", "--list-live-bytes", "95", source, fail=mode != "check")
        assert "needs 96 logical bytes, 0 charged" in report and "main.lsyn:5:40" in report, report
    copied = closure.replace("borrow f:", "f:").replace("assert result", 'assert label("Ada").byte_length() == 6\nassert result')
    exact(copied, "List 192, Text/Bytes 18, Int 0")
    exact("""function make(prefix: Text) -> (Text) -> Text effects []:
    return name => prefix + name

val label = make("ID:")
val decorated: (Text) -> Text effects [] = name => label(name) + "!"
assert decorated("Ada").byte_length() == 7
""", "List 288, Text/Bytes 17, Int 0")
    exact("""function twice(take a: Text) -> Text:
    return a + a
val f: (take Text) -> Text effects [] = twice
val a = "abcd"
assert f(take a).byte_length() == 8
""", "List 0, Text/Bytes 12, Int 0")
    exact("""val items = [1,2,3]
val text = "abc"
val f: () -> UInt[64] effects [] = () => items.length() + text.byte_length()
assert f() == 6
""", "List 384, Text/Bytes 6, Int 48")
    exact("""function mark(a: Text) -> Text:
    return a + "!"
val f: (Text) -> Text effects [mutate] = mark
assert f("Ada").byte_length() == 4
""", "List 0, Text/Bytes 8, Int 0")

    # Equal-sized entries need distinct targets, including after an append.
    handlers = lesson.with_name("live_handlers.lsyn").read_text()
    exact(handlers, "List 96, Text/Bytes 15, Int 8")
    trace = denied(14, "needs 10 logical bytes, 5 charged", "main.lsyn:5:17")
    assert "live data call site" in trace and "main.lsyn:9:8" in trace, trace
    exact(handlers.replace("handlers[1]", "handlers[0]").replace("== 10", "== 6"),
          "List 96, Text/Bytes 12, Int 8")
    array = handlers.replace("List[(Text) -> Text effects []]", "Array[(Text) -> Text effects [], 2]")
    exact(array.replace("[short, twice]", "Array(short, twice)"), "List 0, Text/Bytes 15, Int 0")
    table = handlers.split("val run")[0]
    saved = table.replace("val handlers", "var handlers").replace("[short, twice]", "[short]")
    exact(saved + """val old = handlers
handlers.append(twice)
val a = old[0]
val b = handlers[1]
assert a("hello").byte_length() == 6
assert b("hello").byte_length() == 10
""", "List 160, Text/Bytes 15, Int 8")
    exact("""val first = "x"
val last = "y"
val a: (Text) -> Text effects [] = s => first + s
val b: (Text) -> Text effects [] = s => last + s + last
val table = [a,b]
val run = table[1]
assert run("hello").byte_length() == 7
""", "List 480, Text/Bytes 19, Int 8")
    lookup = table + """match handlers.get(1):
    case Some(run):
        assert run("hello").byte_length() == 10
    case None:
        assert false
"""
    exact(lookup, "List 96, Text/Bytes 15, Int 8")
    exact(lookup.replace("get(1)", "get(-1)").replace("assert false", "assert true"),
          "List 96, Text/Bytes 0, Int 16")
    exact("""val items = ["a","longer"]
assert (items[1] + "!").byte_length() == 7
""", "List 96, Text/Bytes 14, Int 8")
    unknown_index = handlers.replace("handlers[1]", 'handlers["x".scalar_length()]')

    recursive = """function nest(borrow a: Text, n: UInt[64]) -> Text:
    if n == 0:
        return a
    return nest(a,n-1) + "!"
val a = "abcd"
assert nest(a,3).byte_length() == 7
"""
    exact(recursive, "List 0, Text/Bytes 18, Int 0")
    deep = recursive.replace("nest(a,3)", "nest(a,100)").replace("== 7", "== 104")
    unknown_call = recursive.replace("n == 0", "a.scalar_length() == 4")
    for text in [long_loop, unknown_loop, diamonds, deep, unknown_call, unknown_index]:
        source.write_text(text)
        plan = run("check", "--data-cost", "--blob-live-bytes", "256", source)
        assert "live estimate stops here" in plan and "if completed" not in plan, plan


    # Cross-check two successive joins, including empty payloads and UTF-8.
    for a, b, n, op in product(["", "я", "12345678"], ["", "雪", "abcde"], [0, 2], ["==", "!=", "<", ">="]):
        source.write_text(f"""val saved = "{a}"
val first = if saved.byte_length() {op} {n}:
    saved
else:
    "{b}"
val second = if first.byte_length() > 2:
    first + saved
else:
    first + first
assert second.byte_length() >= 0
assert saved.byte_length() >= 0
""")
        observed = []
        for mode in ("check", "start", "start-jit"):
            report = run(mode, "--data-cost", source)
            match = re.search(r"peak live(?: if completed)?: List (\d+), Text/Bytes (\d+), Int (\d+)", report)
            assert match, report
            observed.append(match.groups())
        assert len(set(observed)) == 1, (source.read_text(), observed)
