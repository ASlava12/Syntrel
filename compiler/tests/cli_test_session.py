"""Compare each incremental round with an independent, complete test run."""
from pathlib import Path
import shutil
import json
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

function projected(x: Int) -> Int:
    return x + 3

function factory(n: Int) -> (Int) -> Int effects []:
    val f: (Int) -> Int effects [] = x => projected(x) + n
    val items = [f, f]
    return items[0]

@test
function indirect():
    assert apply(leaf, 1) >= 2

@test
function nested():
    assert apply(factory(2), 1) == 6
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
            compare({"indirect", "nested"})
            compare(set())
            dep.write_text(helper.replace("+ 1", "+ 2"))
            compare({"chain", "indirect"})
            dep.write_text(helper)
            compare({"chain", "indirect"})
            # Only a lifted closure calls projected. It escapes through a list.
            source.write_text(suite + callback.replace("x + 3", "x + 4"))
            compare(set(), failure=True)
            source.write_text(suite + callback)
            compare(both | {"indirect", "nested"})
            compare(set())
            source.write_text(suite + callback.replace("projected(x) + n", "projected(x) - n"))
            compare(set(), failure=True)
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
    for args in [("--aot", source), ("--wall-ms", "1", source)]:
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

# Compare paths as well as names. Two roots intentionally use identical test names.
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    tests = root / "tests"
    nested = tests / "unit"
    nested.mkdir(parents=True)
    (root / "src").mkdir()
    dep = root / "src/helpers.lsyn"
    dep.write_text(helper)
    first, second = tests / "first_test.lsyn", nested / "second_test.lsyn"
    first.write_text(suite)
    second.write_text(suite)
    budget = 1024 * 1024
    session = subprocess.Popen([cli, "test", "--session", "--cache-bytes", str(budget)],
                               cwd=root, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE)
    request = 0

    def check_project(skipped=(), failure=False, reset=False):
        global request
        full = subprocess.run([cli, "test"], cwd=root, text=True, capture_output=True, timeout=15)
        assert full.returncode == int(failure), full
        expected = [line for line in full.stdout.splitlines() if line.startswith("PASS ")]
        for path, name in skipped:
            expected.remove(f"PASS {path.relative_to(root)} {name}")
        command = ":reset\n" if reset else "\n" if request else ""
        session.stdin.write(command + ":changes\n:resources\n")
        session.stdin.flush()
        request += 1
        lines = []
        for line in session.stdout:
            if line.startswith("{"):
                usage = json.loads(line)
                assert usage["ok"] == (not failure) and usage["requests"] == request, usage
                assert 0 < usage["semantic_bytes"] <= budget, usage
                break
            lines.append(line.strip())
        else:
            raise AssertionError(lines)
        assert [line for line in lines if line.startswith("PASS ")] == expected, (lines, full)
        assert any(line.endswith(f", {len(skipped)} reused") for line in lines), lines
        if not expected and not failure:
            assert "All test results reused." in lines, lines
        return lines

    try:
        all_tests = [(f, t) for f in (first, second) for t in ("chain", "other")]
        second_tests = all_tests[2:]
        check_project()
        check_project(all_tests)
        dep.write_text(helper.replace("+ 1", "+ 2"))
        reasons = check_project([(first, "other"), (second, "other")])
        assert sum("dependency recompiled for chain" in line for line in reasons) == 2, reasons
        first.write_text("invalid program\n")
        check_project(second_tests, failure=True)
        first.write_text(suite)
        check_project(second_tests)
        first.unlink()
        check_project(second_tests)
        first.write_text(suite)
        check_project(second_tests)
        first.write_text(suite.replace("assert true", "assert false"))
        check_project(second_tests + [(first, "chain")], failure=True)
        first.write_text(suite)
        check_project(second_tests)
        check_project(reset=True)
        first.unlink()
        second.unlink()
        session.stdin.write("\n:changes\n:resources\n")
        session.stdin.flush()
        assert session.stdout.readline().strip() == "Test baseline cleared."
        assert session.stdout.readline().strip() == "Test discovery failed."
        usage = json.loads(session.stdout.readline())
        assert not usage["ok"] and usage["semantic_bytes"] == 0, usage
        request += 1
        first.write_text(suite)
        second.write_text(suite)
        check_project()
        out, errors = session.communicate(":quit\n", timeout=10)
        assert session.returncode == 1 and "ERROR " in errors and "FAIL " in errors, (out, errors)
    finally:
        if session.poll() is None:
            session.kill()
            session.wait()

    overlap = subprocess.run([cli, "test", "--session", "tests", first, nested], cwd=root,
                             input="\n:quit\n", text=True, capture_output=True, timeout=15)
    assert overlap.returncode == 0 and overlap.stdout.count("PASS ") == 4, overlap
    assert "0 passed, 0 failed, 0 invalid files, 4 reused" in overlap.stdout, overlap
    dep.rename(root / "helpers.lsyn")
    manifest = root / "package.nlpkg"
    manifest.write_text("package sample\nversion 1.0.0\n")
    subprocess.run([cli, "lock", manifest], cwd=root, check=True, capture_output=True, timeout=15)
    package = subprocess.run([cli, "test", "--package", manifest, "--locked", "--session"],
                             input="\n:quit\n", cwd=nested, text=True, capture_output=True, timeout=15)
    assert package.returncode == 0 and "0 passed, 0 failed, 0 invalid files, 4 reused" in package.stdout, package
