"""Combine independent proof targets with test discovery and compare with cold runs."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
edge = Path(__file__).resolve().parents[2] / "examples/edge"
source = """function clamp(value: Int, low: Int, high: Int) -> Int:
    requires low <= high
    ensures low <= result and result <= high
    effects []
    if value < low:
        return low
    if value > high:
        return high
    return value

function leaf(x: UInt[8]) -> UInt[8]:
    requires x <= 253
    return x + 1

function safe(x: UInt[8]) -> UInt[8]:
    requires x <= 253
    ensures result == x + 1
    return leaf(x)

@test
function middle():
    assert clamp(5, 0, 10) == 5
"""
name = "numbers_test.lsyn"
targets = ["--prove", name, "clamp", "--prove", name, "safe"]


def run(*args, stdin="", cwd=None):
    return subprocess.run([cli, *args], cwd=cwd or root, text=True, capture_output=True,
                          input=stdin, timeout=30)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    path = root / name
    path.write_text(source)
    budget = 1 << 20
    proc = subprocess.Popen([cli, "test", "--session", "--both", "--cache-bytes", str(budget), *targets],
                            cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    count = 0

    def edit(code, hits, tests, reset=False):
        global count
        path.write_text(code)
        cold = run("test", "--both", *targets)
        fresh = [run("prove", name, symbol) for symbol in ("clamp", "safe")]
        ordinary = run("test", "--both")
        assert cold.returncode == max(r.returncode for r in [ordinary, *fresh]), cold
        command = ":reset\n" if reset else "\n" if count else ""
        proc.stdin.write(command + ":changes\n:resources\n")
        proc.stdin.flush()
        count += 1
        lines = []
        for line in proc.stdout:
            if line.startswith("{"):
                stats = json.loads(line)
                assert stats["requests"] == count and stats["ok"] == (cold.returncode == 0), stats
                assert 0 < stats["semantic_bytes"] <= budget, stats
                break
            lines.append(line)
        else:
            raise AssertionError(lines)
        output = "".join(lines)
        assert tests in output, output
        assert [int(n) for n in re.findall(r"^(\d+) reused, \d+ checked,", output, re.M)] == hits, output
        for result in fresh:
            if result.returncode:
                assert result.stderr in output and result.stderr in cold.stderr, (output, result, cold)
            else:
                assert result.stdout in output and result.stdout in cold.stdout, output
        return output

    try:
        all_pass = "1 passed, 0 failed, 0 reused"
        unchanged = "0 passed, 0 failed, 1 reused"
        edit(source, [0, 0], all_pass)
        assert "No proofs rechecked" in edit(source, [1, 1], unchanged)
        edit(source.replace("== 5", "== 4"), [1, 1], "0 passed, 1 failed, 0 reused")
        edit(source, [1, 1], all_pass)
        # Regression outside the input exercised by the example test.
        output = edit(source.replace("return high", "return value"), [1], all_pass)
        assert "proof failed clamp" in output and "Test baseline cleared" not in output, output
        edit(source, [0, 1], all_pass)
        assert "proof failed safe" in edit(source.replace("return x + 1", "return x + 2"), [1], unchanged)
        edit(source, [1, 0], unchanged)
        assert "cache reset" in edit(source, [0, 0], all_pass, reset=True)
        proc.communicate(":quit\n", timeout=10)
        assert proc.returncode == 1
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    zero = run("test", "--session", "--cache-bytes", "0", *targets, stdin="\n:resources\n:quit\n")
    assert zero.returncode == 0 and zero.stdout.count("0 reused, 1 checked, 0 cache bytes") == 4, zero
    assert json.loads(zero.stdout.splitlines()[-1])["semantic_bytes"] == 0, zero
    for args in [(), (name,), (name, "--both")]:
        result = run("test", "--prove", *args)
        assert result.returncode and "E_ARGUMENT" in result.stderr, result

    result = run("test", "--session", "--prove", "http/http2/check.lsyn", "checked_frame",
                 "--prove", "http/http2/frame.lsyn", "Header", cwd=edge, stdin="\n:quit\n")
    assert result.returncode == 0 and "PROVED: BinaryHeader Header" in result.stdout, result
    assert "1 reused, 0 checked," in result.stdout and "30 reused, 0 checked," in result.stdout, result
    assert "0 passed, 0 failed, 0 invalid files, 42 reused" in result.stdout, result
