"""Cross-check stable sorting against Python in all execution modes."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "sort.lsyn"
    rng = random.Random(276)
    tests = ["""from std import list

@test
function snapshots():
    val values = [5, 1, 4, 3, 1]
    var ordered = list.sorted(values)
    assert ordered == [1, 1, 3, 4, 5]
    ordered[0] = 100
    assert values == [5, 1, 4, 3, 1]
    assert list.sorted(["я", "а", "я"]) == ["а", "я", "я"]
    val rows = [(1, "z"), (0, "b"), (1, "a"), (0, "a")]
    assert list.sorted_by(rows, row => row[0]) == [(0, "b"), (0, "a"), (1, "z"), (1, "a")]

@test
function larger():
    var input: List[Int] = []
    for i in range(0, 1001):
        input.append(1000 - i)
    val result = list.sorted(input)
    assert result.length() == 1001
    for (i, n) in enumerate(result):
        assert n == (i as Int)

function compare_rows(rows: List[(Int, Int)], descending: Bool) -> List[(Int, Int)]:
    return list.sorted_with(rows, (a, b) => a[0] != b[0] and ((a[0] < b[0]) != descending))
"""]
    for size in (0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33):
        rows = [(rng.randint(-3, 3), i) for i in range(size)]
        ascending = sorted(rows, key=lambda row: row[0])
        descending = sorted(rows, key=lambda row: row[0], reverse=True)
        tests.append(f"""
@test
function size_{size}():
    val rows: List[(Int, Int)] = {rows}
    val ascending: List[(Int, Int)] = {ascending}
    val descending: List[(Int, Int)] = {descending}
    assert list.sorted_by(rows, row => row[0]) == ascending
    assert compare_rows(rows, true) == descending
    assert compare_rows(rows, false) == ascending
""")
    source.write_text("".join(tests))
    for mode in ("--both", "--aot"):
        p = subprocess.run([cli, "test", mode, source], capture_output=True, text=True, timeout=30)
        assert p.returncode == 0 and not p.stderr and "17 passed, 0 failed" in p.stdout, p

    source.write_text("""from std import list
function noisy(x: Int) -> Int:
    ignore console.write_line("call")
    return x

val result = list.sorted_by([3, 1], noisy)
""")
    p = subprocess.run([cli, "check", source], capture_output=True, text=True, timeout=10)
    assert p.returncode == 1 and "E_EFFECT" in p.stderr and "io" in p.stderr, p
