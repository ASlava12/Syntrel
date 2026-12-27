"""CLI session budget boundaries and cold/incremental equivalence."""
from pathlib import Path
import json
import runpy
import subprocess
import sys
import tempfile

cli = sys.argv[1]
bench = runpy.run_path(str(Path(__file__).resolve().parents[1] / "benchmark-session.py"))
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    main = root / "main.lsyn"
    worker = root / "worker.lsyn"
    main.write_text(bench["MAIN"])
    worker.write_text(bench["WORKER"].format(1000))

    def check(budget):
        run = subprocess.run([cli, "check", "--cache-bytes", str(budget), "--session", main],
                             input=":resources\n:resources\n\n:reset\n:resources\n:quit\n", capture_output=True, text=True, timeout=15, check=True)
        rows = [tuple(map(int, row.groups())) for row in bench["CHECK"].finditer(run.stdout)]
        assert len(rows) == 3 and rows[0] == rows[-1], run
        assert all(size <= budget and total == checked+reused == 3 for total, reused, checked, size in rows)
        stats = [json.loads(line) for line in run.stdout.splitlines() if line.startswith("{")]
        assert [r["requests"] for r in stats] == [1, 1, 3], stats
        for r in stats:
            assert r["ok"] and r["semantic_bytes"] == rows[0][3] and r["object_bytes"] == 0, r
            assert r["transport"] == "none" and r["published_bytes"] == r["archive_bytes"] == 0, r
        return rows[1]

    assert check(0) == check(1) == (3, 0, 3, 0)
    full = check(8388608)
    assert full[1] == 3 and full[3] > 0
    partial = check(full[3]-1)
    assert 0 < partial[1] < 3, partial

    # Crossing the initial allocation size cannot change program validity.
    large = root / "large.lsyn"
    base = b"function count() -> Int:\n    return 0\n#"
    large.write_bytes(base.ljust(4*1024*1024, b"a"))
    accepted = subprocess.run([cli, "check", "--session", "--cache-bytes", "0", large],
                              input=":resources\n:quit\n", text=True, capture_output=True, timeout=15, check=True)
    stats = json.loads(accepted.stdout.splitlines()[-1])
    assert stats["ok"] and not stats["semantic_bytes"], stats
    with large.open("ab") as stream:
        stream.write(b"x")
    grown = subprocess.run([cli, "check", "--session", large],
                           input=":resources\n:quit\n", text=True, capture_output=True, timeout=15, check=True)
    stats = json.loads(grown.stdout.splitlines()[-1])
    assert stats["ok"] and stats["requests"] == 1, stats
    # Parse the suffix too. A rejected load still answers :resources.
    with large.open("ab") as stream:
        stream.write(b"\nfunction broken(\n")
    rejected = subprocess.run([cli, "check", "--session", large],
                              input=":resources\n:quit\n", text=True, capture_output=True, timeout=15)
    assert rejected.returncode == 1 and "error[E_SYNTAX]" in rejected.stderr, rejected
    stats = json.loads(rejected.stdout.splitlines()[-1])
    assert not stats["ok"] and stats["requests"] == 1, stats
    large.unlink()

    for opts in (["build", "-O1"], ["build", "-O0", "-O2"], ["check", "--cache-bytes", "0"], ["build", "--cache-bytes", "1"],
                 ["start", "--cache-bytes", "0"], ["check", "--session", "--cache-bytes", "-1"],
                 ["build", "--session", "--cache-bytes", "18446744073709551616"],
                 ["check", "--session", "--cache-bytes", "0", "--cache-bytes", "1"]):
        run = subprocess.run([cli, *opts, main], input=b"", capture_output=True, timeout=10)
        assert run.returncode and b"E_ARGUMENT" in run.stderr, run

    # Invalid settings must leave the session and its last level usable.
    run = subprocess.run([cli, "build", "-O0", "--session", main, root / "level"],
                         input=":opt -O3\n:resources\n:opt -O0\n:opt -O2\n:quit\n",
                         text=True, capture_output=True, timeout=30)
    assert run.returncode == 1 and "error[E_ARGUMENT]" in run.stderr, run
    info = json.loads(next(line for line in run.stdout.splitlines() if line.startswith("{")))
    assert info["requests"] == 1 and info["ok"], info
    rows = [match.groups() for row in run.stdout.splitlines() if (match := bench["OBJECT"].fullmatch(row))]
    assert [row[3:5] for row in rows] == [("0", "3"), ("3", "0"), ("0", "3")], run
    bench["observe"](root / "level", 3)

    # Change an imported function's signature, effect and the dependency
    # itself, then restore the original inputs in the same live session.
    executable, clean = root / "app", root / "cold"
    with subprocess.Popen([cli, "build", "--session", main, executable], text=True, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        try:
            def compare(expected, output=b"", initial=False, checked=None):
                if not initial:
                    proc.stdin.write("\n")
                    proc.stdin.flush()
                # A previous rejected input can leave source excerpts before the report.
                for line in proc.stdout:
                    if line.startswith(("AOT object ", "error[")):
                        break
                else:
                    raise AssertionError("compiler stopped before the next build")
                assert bench["OBJECT"].fullmatch(line.strip()), line
                line = proc.stdout.readline()
                check_row = bench["CHECK"].fullmatch(line.strip())
                assert check_row, line
                if checked is not None:
                    assert int(check_row.group(3)) == checked, line
                for _ in range(int(check_row.group(3))):
                    assert proc.stdout.readline().startswith("  ")
                subprocess.run([cli, "build", main, clean], check=True, timeout=30)
                for path in (executable, clean):
                    run = subprocess.run([path], capture_output=True, timeout=10)
                    assert (run.returncode, run.stdout, run.stderr) == (expected, output, b""), run

            compare(3, initial=True)
            wide = bench["WORKER"].format(1001).replace("UInt[32]", "UInt[64]")
            worker.write_text(wide)
            compare(4)
            worker.write_text(wide.replace("    return", '    ignore stdout.write_line("changed")\n    return'))
            compare(4, b"changed\n")
            extra = root / "extra.lsyn"
            extra.write_text("module extra\npublic function delta() -> UInt[64]:\n    return 1002\n")
            worker.write_text(wide.replace("module worker", "module worker\nfrom extra import delta")
                             .replace("1001", "delta()"))
            compare(5)
            extra.write_text(extra.read_text().replace("1002", "1003"))
            compare(6)
            # Changing a private initializer changes the value embedded in
            # the importing module even when no function signature changes.
            extra.write_text("module extra\npublic const DELTA: UInt[64] = BASE + 1\nconst BASE: UInt[64] = 1003\n")
            worker.write_text(wide.replace("module worker", "module worker\nfrom extra import DELTA")
                             .replace("1001", "DELTA"))
            compare(7)
            extra.write_text(extra.read_text().replace("1003", "1004"))
            compare(8)
            worker.write_text(bench["WORKER"].format(1000))
            extra.unlink()
            compare(3)
            # Two files resolve different spellings to the same exported
            # type. Edit one caller, then change the type in both callers
            # without changing their source. Compare every binary to cold.
            common = """module extra
public type Width = UInt[16]
public function produce() -> Width:
    return 20
public function identity[T](x: T) -> T:
    return x
"""
            extra.write_text(common)
            worker.write_text("""module worker
from extra import Width as W, identity, produce
public function read() -> W:
    return identity::[W](produce())
""")
            main.write_text("""module app
import extra as source
from worker import read
@entry
function main() -> ExitStatus:
    if read() + source.identity::[source.Width](source.produce()) == 40:
        return ExitStatus(7)
    return ExitStatus(8)
""")
            compare(7)
            worker.write_text(worker.read_text().replace("produce())", "produce()) + 1"))
            compare(8)
            extra.write_text(common.replace("UInt[16]", "UInt[32]"))
            compare(8)
            # Narrowing the type supplied by the other arm must recheck
            # the untouched literal, even when that arm is never executed.
            numbers = """module extra
public function numbers(n: UInt[16]) -> List[UInt[16]]:
    return [n]
"""
            extra.write_text(numbers)
            pick = """module app
from extra import numbers as make
@entry
function main() -> ExitStatus:
    val xs = if true:
        [256]
    else:
        make(2)
    if xs[0] == 255:
        return ExitStatus(7)
    return ExitStatus(8)
"""
            main.write_text(pick)
            compare(8)
            previous = bench["signature"](executable)
            extra.write_text(numbers.replace("UInt[16]", "UInt[8]"))
            proc.stdin.write("\n")
            proc.stdin.flush()
            error = proc.stdout.readline()
            assert "error[E_LITERAL]" in error and "UInt[8]" in error, error
            assert ":6:10" in proc.stdout.readline()
            assert bench["signature"](executable) == previous
            assert subprocess.run([executable], timeout=10).returncode == 8
            main.write_text(pick.replace("[256]", "[255]"))
            compare(7)
            compare(7, checked=0)
            # Replay a mixed iterator chain including its lifted predicate.
            # Only the named transformation changes on the second build.
            mixed = """from std import iter

function transform(n: Int) -> Int:
    return n + OFFSET

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val values = (
        range(1000)
        |> iter.map(it, transform)
        |> iter.filter(it, n => n % 2 == 0)
        |> iter.limit(it, count = 4)
    )
    for n in values:
        stdout.write_line(f"{n}")?
    return Ok(ExitStatus(0))
"""
            main.write_text(mixed.replace("OFFSET", "1"))
            compare(0, b"2\n4\n6\n8\n")
            main.write_text(mixed.replace("OFFSET", "3"))
            compare(0, b"4\n6\n8\n10\n", checked=1)
            compare(0, b"4\n6\n8\n10\n", checked=0)
            # A change in the callback result reaches the downstream
            # predicate. Keep the executable until the predicate is fixed.
            text_map = mixed.replace("transform(n: Int) -> Int:", "transform(n: Int) -> Text:").replace(
                "n + OFFSET", 'f"{n}"')
            previous = bench["signature"](executable)
            main.write_text(text_map)
            proc.stdin.write("\n")
            proc.stdin.flush()
            error = proc.stdout.readline()
            assert "error[E_TYPE]" in error and "operator '%' requires integer operands, found Text and Int" in error, error
            assert ":11:35" in proc.stdout.readline()
            assert bench["signature"](executable) == previous
            assert subprocess.check_output([executable], timeout=10) == b"4\n6\n8\n10\n"
            main.write_text(text_map.replace("n % 2 == 0", "not n.is_empty()"))
            compare(0, b"0\n1\n2\n3\n")
            compare(0, b"0\n1\n2\n3\n", checked=0)
            generic = mixed.replace("transform(n: Int) -> Int:", "transform[T](n: T) -> T:").replace(
                "n + OFFSET", "n")
            main.write_text(generic)
            compare(0, b"0\n2\n4\n6\n")
            compare(0, b"0\n2\n4\n6\n", checked=0)
            # Rebind one local generic name without changing the use site.
            aliased = generic.replace("    val values =", "    val convert = transform\n    val values =").replace(
                "iter.map(it, transform)", "iter.map(it, convert)").replace(
                "@entry", "function zero[T](n: T) -> Int:\n    ignore n\n    return 0\n\n@entry")
            main.write_text(aliased)
            compare(0, b"0\n2\n4\n6\n")
            main.write_text(aliased.replace("val convert = transform", "val convert = zero"))
            compare(0, b"0\n0\n0\n0\n")
            compare(0, b"0\n0\n0\n0\n", checked=0)
            worker.write_text(bench["WORKER"].format(1000))
            main.write_text(bench["MAIN"])
            extra.unlink()
            compare(3)
            # A failed check must preserve the previous publication. Repair
            # in the same process, without a cache reset or a stale hit.
            previous = bench["signature"](executable)
            worker.write_text(bench["WORKER"].format("true"))
            proc.stdin.write("\n")
            proc.stdin.flush()
            error = proc.stdout.readline()
            assert error.startswith("error[E_TYPE]"), error
            assert bench["signature"](executable) == previous
            bench["observe"](executable, 3)
            proc.stdin.write(":resources\n")
            proc.stdin.flush()
            info = json.loads(next(line for line in proc.stdout if line.startswith("{")))
            assert not info["ok"] and info["transport"] == "none", info
            assert info["archive_bytes"] == info["published_bytes"] == info["report_bytes"] == 0, info
            worker.write_text(bench["WORKER"].format(1004))
            compare(7)
            proc.communicate(":quit\n", timeout=10)
            assert proc.returncode == 1  # Session remembers the rejected input.
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()

for budget in (0, 1, 32769, 8388608):
    result = bench["measure"](cli, 3, budget, 3, with_resources=True)
    if budget <= 1:
        assert result["semantic_peak_bytes"] == result["object_peak_bytes"] == 0, result
        assert result["generated_after_initial"] == 9 and result["unchanged_repeats"] == 0, result
    if budget == 8388608:
        assert result["generated_after_initial"] == 3, result


# Exercise an entire mixed cycle with caching disabled and with room for
# both caches. The link receipt itself is platform-dependent.
for budget in (0, 131072):
    result = bench["measure"](cli, 10, budget, 1, with_resources=True, mixed=True)
    assert result["clean_checks"] == 11 and result["optimization_switches"] == 2, result
    assert result["semantic_rechecks_on_switch"] == (0 if budget else 7), result
    if not budget:
        assert result["generated_after_initial"] == 33 and not result["unchanged_repeats"], result
    else:
        assert result["generated_after_initial"] < 33, result

# A second process can replace the destination while the session is idle.
# Use the same compiler locally. The isolated LLVM verifier also exercises
# this path with two different releases in both directions.
result = bench["measure"](cli, 1, 131072, 1, with_resources=True, reference_cli=cli)
assert result["restored_outputs"] == result["reference_checks"] == 2, result
