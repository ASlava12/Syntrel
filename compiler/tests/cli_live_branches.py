"""Static live charges across joins match the execution engines."""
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

    # Unsupported operations, back edges and large path trees retain a prefix only.
    cycle = """var n: UInt[64] = 0
var text = "a"
while n < 3:
    text = text + "x"
    n += 1
assert text.byte_length() == 4
"""
    diamonds = 'var text = "a"\n' + ('text = if text.scalar_length() == 1:\n    "b"\nelse:\n    "c"\n' * 24)
    call = """function example() -> Text:
    return "a"

val text = if true:
    example()
else:
    "b"
assert text.byte_length() == 1
"""
    for text in [cycle, diamonds, call]:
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
