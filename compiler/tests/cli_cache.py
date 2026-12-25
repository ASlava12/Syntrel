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
            def compare(expected, output=b"", initial=False):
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
            worker.write_text(bench["WORKER"].format(1000))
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
