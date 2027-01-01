"""Static live charges across joins and loops match the execution engines."""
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
    for text in [long_loop, unknown_loop, diamonds, call]:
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
