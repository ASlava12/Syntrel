"""Compare each incremental round with an independent, complete test run."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
edge = Path(__file__).resolve().parents[2] / "examples/edge/tests/range_test.lsyn"
suite = """from helpers import leaf

function mid() -> Int:
    return leaf(1)

@test
function chain():
    assert mid() >= 2

@test
function other():
    assert true
"""
helper = """module helpers

public function leaf(n: Int) -> Int:
    requires n >= 0
    return n + 1
"""
callback = """
function apply(f: (Int) -> Int effects [], n: Int) -> Int:
    return f(n)

@test
function indirect():
    assert apply(leaf, 1) >= 2
"""

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    source = root / "suite.lsyn"
    dep = root / "helpers.lsyn"
    both = {"chain", "other"}
    def compare(expected, command="", failure=False):
        full = subprocess.run([*args, source], cwd=root, text=True, capture_output=True, timeout=15)
        assert full.returncode == int(failure), full
        if command is not None:
            session.stdin.write(command + "\n")
            session.stdin.flush()
        ran = set()
        while True:
            line = session.stdout.readline().strip()
            if line.startswith("PASS "):
                ran.add(line.split()[-1])
                assert line in full.stdout, (line, full)
            elif line.endswith(" reused"):
                count = full.stdout.count("PASS ")
                assert line == f"{len(ran)} passed, {int(failure)} failed, {count-len(ran)} reused", line
                if not failure:
                    break
            elif line == "Test baseline cleared.":
                assert failure, full
                break
            else:
                raise AssertionError((line, session.poll()))
        assert ran == expected, (ran, expected, full)

    for mode in [[], ["--both"]]:
        source.write_text(suite)
        dep.write_text(helper)
        args = [cli, "test", *mode]
        session = subprocess.Popen([*args, "--session", source], cwd=root, text=True,
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

        try:
            compare(both, None)
            compare(set())
            dep.write_text(helper.replace("(n:", "(value:").replace(" n ", " value "))
            compare({"chain"})
            dep.write_text(helper)
            compare({"chain"})
            dep.write_text(helper.replace("+ 1", "+ 2"))
            compare({"chain"})
            dep.write_text(helper)
            compare({"chain"})
            dep.write_text(helper.replace(">= 0", ">= 1"))
            compare({"chain"})
            dep.write_text(helper.replace(">= 0", ">= 2"))
            compare(set(), failure=True)
            dep.write_text(helper)
            compare(both)
            source.write_text(suite.replace("assert true", "assert 2 == 2"))
            compare({"other"})
            source.write_text("invalid program\n")
            compare(set(), failure=True)
            source.write_text(suite)
            compare(both)
            compare(both, ":reset")
            source.write_text(suite + callback)
            compare(both | {"indirect"})
            compare(both | {"indirect"})
            out, errors = session.communicate(":quit\n", timeout=10)
            assert session.returncode == 1 and " chain" in errors and "ERROR " in errors, (out, errors)
        finally:
            if session.poll() is None:
                session.kill()
                session.wait()

    def rounds(*args):
        return subprocess.run([cli, "test", "--session", *args], cwd=root, text=True,
                              input="\n:quit\n", capture_output=True, timeout=15)

    source.write_text(suite)
    disabled = rounds("--cache-bytes", "0", source)
    assert disabled.returncode == 0 and disabled.stdout.count("2 passed, 0 failed, 0 reused") == 2, disabled
    for args in [(), (source, source), ("--aot", source), ("--wall-ms", "1", source)]:
        result = rounds(*args)
        assert result.returncode and "E_ARGUMENT" in result.stderr, result
    # Edge imports unrelated callbacks. Only ranges_are_bytes uses the adapter.
    shutil.copytree(edge.parents[1] / "src", root / "src")
    (root / "tests").mkdir()
    source = root / "tests" / edge.name
    shutil.copyfile(edge, source)
    adapter = root / "src/http1_range.lsyn"
    args = [cli, "test"]
    session = subprocess.Popen([*args, "--session", source], cwd=root, text=True,
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        compare({"ranges", "ranges_are_bytes", "range_validator", "range_conditions", "maximum_position"}, None)
        compare(set())
        adapter.write_text(adapter.read_text().replace('if close:', 'if not not close:'))
        compare({"ranges_are_bytes"})
        out, errors = session.communicate(":quit\n", timeout=10)
        assert session.returncode == 0, (out, errors)
    finally:
        if session.poll() is None:
            session.kill()
            session.wait()
