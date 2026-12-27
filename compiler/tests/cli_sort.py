"""Cross-check stable sorting against Python in all execution modes."""
from pathlib import Path
import bisect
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
    assert list.lower_bound(["а", "я", "я"], "я") == 1
    assert list.upper_bound(["а", "я", "я"], "я") == 3
    val names = [(2, "а"), (1, "я"), (3, "я")]
    val prefix = "key:"
    assert list.lower_bound_by(names, "key:я", row => prefix + row[1]) == 1
    assert list.upper_bound_by(names, "key:я", row => prefix + row[1]) == 3
    assert list.binary_search_by(names, "key:я", row => prefix + row[1]) == Some(1 as UInt[64])
    assert list.binary_search_by(names, "key:б", row => prefix + row[1]) == None
    assert list.binary_search(["", "a", "a", "b"], "") == Some(0 as UInt[64])
    assert list.binary_search(["", "a", "a", "b"], "a") == Some(1 as UInt[64])
    assert list.partition_point([true, true, false], item => item) == 2
    assert list.partition_point([1, 2, 3], item => false) == 0
    assert list.partition_point([1, 2, 3], item => true) == 3
    val rows = [(1, "z"), (0, "b"), (1, "a"), (0, "a")]
    assert list.sorted_by(rows, row => row[0]) == [(0, "b"), (0, "a"), (1, "z"), (1, "a")]

@test
function larger():
    var input: List[Int] = []
    for i in range(0, 1001):
        input.append(1000 - i)
    val result = list.sorted(input)
    assert result.length() == 1001
    assert list.lower_bound(result, 777) == 777
    assert list.upper_bound(result, 1000) == 1001
    for (i, n) in enumerate(result):
        assert n == (i as Int)

function compare_rows(rows: List[(Int, Int)], descending: Bool) -> List[(Int, Int)]:
    return list.sorted_with(rows, (a, b) => a[0] != b[0] and ((a[0] < b[0]) != descending))
"""]
    for size in (0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33):
        rows = [(rng.randint(-3, 3), i) for i in range(size)]
        ascending = sorted(rows, key=lambda row: row[0])
        descending = sorted(rows, key=lambda row: row[0], reverse=True)
        keys = [row[0] for row in ascending]
        left = [bisect.bisect_left(keys, key) for key in range(-4, 5)]
        right = [bisect.bisect_right(keys, key) for key in range(-4, 5)]
        tests.append(f"""
@test
function size_{size}():
    val rows: List[(Int, Int)] = {rows}
    val ascending: List[(Int, Int)] = {ascending}
    val descending: List[(Int, Int)] = {descending}
    assert list.sorted_by(rows, row => row[0]) == ascending
    assert compare_rows(rows, true) == descending
    assert compare_rows(rows, false) == ascending
    val keys: List[Int] = {keys}
    val left: List[UInt[64]] = {left}
    val right: List[UInt[64]] = {right}
    for (i, target) in enumerate(range(-4, 5)):
        assert list.lower_bound(keys, target) == left[i]
        assert list.upper_bound(keys, target) == right[i]
        assert list.lower_bound_by(ascending, target, row => row[0]) == left[i]
        assert list.upper_bound_by(ascending, target, row => row[0]) == right[i]
        if left[i] == right[i]:
            assert list.binary_search(keys, target) == None
            assert list.binary_search_by(ascending, target, row => row[0]) == None
        else:
            assert list.binary_search(keys, target) == Some(left[i])
            assert list.binary_search_by(ascending, target, row => row[0]) == Some(left[i])
        assert list.partition_point(ascending, row => row[0] < target) == left[i]
        assert list.partition_point(descending, row => row[0] > target) == keys.length() - right[i]
""")
    source.write_text("".join(tests))
    for mode in ("--both", "--aot"):
        p = subprocess.run([cli, "test", mode, source], capture_output=True, text=True, timeout=30)
        assert p.returncode == 0 and not p.stderr and "17 passed, 0 failed" in p.stdout, p

    for call in ("sorted_by([3, 1], noisy)", "lower_bound_by([1, 3], 2, noisy)",
                 "upper_bound_by([1, 3], 2, noisy)", "binary_search_by([1, 3], 2, noisy)"):
        source.write_text(f"""from std import list
function noisy(x: Int) -> Int:
    ignore console.write_line("call")
    return x

val result = list.{call}
""")
        p = subprocess.run([cli, "check", source], capture_output=True, text=True, timeout=10)
        assert p.returncode == 1 and "E_EFFECT" in p.stderr and "io" in p.stderr, p
    source.write_text("""from std import list
function noisy(x: Int) -> Bool:
    ignore console.write_line("call")
    return x < 2

val result = list.partition_point([1, 2], noisy)
""")
    p = subprocess.run([cli, "check", source], capture_output=True, text=True, timeout=10)
    assert p.returncode == 1 and "E_EFFECT" in p.stderr and "io" in p.stderr, p
