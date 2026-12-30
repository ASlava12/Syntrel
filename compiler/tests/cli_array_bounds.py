"""Per-access unsigned bounds, including both successors and operand orders."""
from pathlib import Path
import subprocess
import sys
import tempfile

fixture = Path(__file__).parent / "fixtures/array_bounds.lsyn"


def run(*args, invalid=False):
    p = subprocess.run([sys.argv[1], *args], text=True, capture_output=True)
    if invalid:
        assert p.returncode != 0 and "error[E_INDEX]" in p.stderr, (args, p)
    else:
        assert p.returncode == 0, (args, p)
    return p.stdout.strip()


def check_count(path, name, expected):
    report = run("emit-object", path, name, obj, *target, "--report")
    if target:
        assert "undefined" not in report and "runtime" not in report, report
    fields = dict(line.split("\t") for line in report.splitlines())
    assert int(fields.get("array_checks_elided", 0)) == expected, (name, report, expected)


with tempfile.TemporaryDirectory() as folder:
    target = ("riscv64-none", "--stack-guard") if "riscv64-none\t" in run("targets") else ()
    obj = Path(folder) / "test.o"
    for mode in ("--both", "--aot"):
        run("test", mode, fixture)
    for name, count in (("run3", 1), ("run0", 0), ("shifted", 1), ("wrong", 0),
                        ("after", 0), ("store", 3), ("merge", 0), ("decreasing", 1),
                        ("guarded", 1), ("signed_index", 0), ("empty_read", 0),
                        ("offset", 0), ("unsafe_write", 2), ("even", 2), ("odd", 1),
                        ("triples", 1), ("mixed", 1), ("uneven", 0), ("dynamic", 0),
                        ("wrapped", 0), ("write_pairs", 3), ("incomplete_write", 2),
                        ("rows", 2), ("pair_rows", 4), ("cube", 3),
                        ("change", 0), ("grow", 0), ("write_row", 2)):
        check_count(fixture, name, count)
    for args in (("wrong",), ("after",), ("merge", "true"), ("unsafe_write", "3"),
                 ("signed_index", "-1"), ("empty_read", "0"), ("offset", "2"),
                 ("odd",), ("incomplete_write",), ("uneven", "false"), ("dynamic", "1"), ("wrapped",),
                 ("change", "true"), ("grow", "true"), ("write_row", "true"),
                 ("unsafe_write", str(2**64 - 1))):
        for mode in ("run", "jit"):
            run(mode, fixture, *args, invalid=True)
    # The array contains exactly indices 0..2. Compare with 3, so only
    # strict upper bounds can discharge the check. Test equality as well
    # as a larger value on branches that exclude equality.
    path = Path(folder) / "edges.lsyn"
    for op, compare in (("<", int.__lt__), ("<=", int.__le__),
                        (">", int.__gt__), (">=", int.__ge__)):
        for reverse in (False, True):
            lhs, rhs = ("3", "i") if reverse else ("i", "3")
            for on_true in (False, True):
                yes, no = ("values[i]", "0") if on_true else ("0", "values[i]")
                path.write_text(f"""function edge(i: UInt[64]) -> UInt[64]:
    val values = array.fill(5 as UInt[64], 3)
    if {lhs} {op} {rhs}:
        return {yes}
    return {no}
""")
                invalid = []
                for i in (0, 2, 3, 4):
                    taken = compare(3, i) if reverse else compare(i, 3)
                    access = taken == on_true
                    fails = access and i >= 3
                    invalid.append(fails)
                    result = run("jit", path, "edge", str(i), invalid=fails)
                    if not fails:
                        assert result == ("5" if access else "0"), (path.read_text(), i, result)
                check_count(path, "edge", int(not any(invalid)))

    # Independent oracle: enumerate each concrete progression and compare
    # interpreter, JIT and guard count, including partial final groups.
    for step in range(2, 8):
        for start in range(step):
            for size in (2 * step - 1, 2 * step, 2 * step + 1):
                for offset in sorted({1, step - 1, step}):
                    path.write_text(f"""function walk() -> UInt[64]:
    val values = array.fill(1 as UInt[64], {size})
    var i: UInt[64] = {start}
    var acc: UInt[64] = 0
    while i < {size}:
        acc += values[i + {offset}]
        i += {step}
    return acc
""")
                    indices = range(start, size, step)
                    safe = all(i + offset < size for i in indices)
                    check_count(path, "walk", int(safe))
                    for mode in ("run", "jit"):
                        result = run(mode, path, "walk", invalid=not safe)
                        if safe:
                            assert int(result) == len(indices), (path.read_text(), mode, result)
