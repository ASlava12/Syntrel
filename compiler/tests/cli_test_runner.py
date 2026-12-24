"""Only the explicit source's tests run, never its script or imported tests."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory() as work:
    root = Path(work)

    scratch = root / "temporary files"
    scratch.mkdir()
    os.environ["TMPDIR"] = str(scratch)

    def run(*args, status=0):
        p = subprocess.run([cli, *args], cwd=root, text=True, capture_output=True, timeout=15)
        assert p.returncode == status, p
        if args[0] == "test":
            pos = args.index("--locked") + 1 if "--locked" in args else 1
            for mode in ("--jit", "--both", "--aot"):
                result = subprocess.run([cli, *args[:pos], mode, *args[pos:]], cwd=root, text=True,
                                        capture_output=True, timeout=20)
                assert result.returncode == status and result.stdout == p.stdout, (p, result)
                assert "E_TEST_MISMATCH" not in result.stderr, result
                if mode == "--aot":
                    def failures(output):
                        return re.findall(r"^FAIL .*|error\[\w+\]", output, re.M)
                    assert failures(result.stderr) == failures(p.stderr), (p, result)
                    assert not list(scratch.glob(".new-lang-link*"))
                else:
                    assert result.stderr == p.stderr, (p, result)
        return p

    helpers = root / "helpers.lang"
    helpers.write_text("""module helpers
public function twice(value: Int) -> Int:
    return value * 2

@test
function imported_failure():
    assert false
""")
    suite = root / "suite.lang"
    suite.write_text("""module suite
from helpers import twice

@test
function first():
    assert twice(21) == 42

@test
function second() -> Unit:
    assert twice(-1) == -2

assert false
""")
    success = run("test", "suite.lang")
    assert success.stdout.splitlines() == ["PASS suite.lang first", "PASS suite.lang second",
                                         "2 passed, 0 failed, 0 invalid files"], success
    assert not success.stderr, success
    assert "E_ASSERT" in run("start", "suite.lang", status=1).stderr
    run("check", "helpers.lang")
    failed = run("test", "helpers.lang", "suite.lang", status=1)
    assert "2 passed, 1 failed" in failed.stdout and "FAIL helpers.lang imported_failure" in failed.stderr, failed
    assert "E_ASSERT" in failed.stderr and "assert false" in failed.stderr, failed

    cases = root / "cases.lang"
    cases.write_text("""function spin():
    while true:
        pass

@test
function runaway():
    spin()

@test
function bad():
    assert false, "example failure"

@test
function later():
    assert true
""")
    failed = run("test", "--steps", "100", "--trace", "cases.lang", status=1)
    assert "E_LIMIT" in failed.stderr and "E_ASSERT" in failed.stderr and "example failure" in failed.stderr, failed
    assert "PASS cases.lang later" in failed.stdout and "1 passed, 2 failed" in failed.stdout, failed

    # Each deadline includes process startup. Leave headroom for the two
    # finite tests under parallel builds, and identify the exact timeout.
    timeout = subprocess.run([cli, "test", "--aot", "--wall-ms", "1500", "--steps", "1000000000000",
                              "cases.lang"], cwd=root, text=True, capture_output=True, timeout=15)
    assert timeout.returncode == 1 and timeout.stderr.count("timed out") == 1, timeout
    assert "FAIL cases.lang runaway\nerror[E_LIMIT]: native test timed out" in timeout.stderr, timeout
    assert "FAIL cases.lang bad" in timeout.stderr and "E_ASSERT" in timeout.stderr, timeout
    assert "example failure" in timeout.stderr and "PASS cases.lang later" in timeout.stdout, timeout
    assert not list(scratch.glob(".new-lang-link*"))

    cases.write_text("""function log_message() -> Result[Unit, ConsoleError]:
    return console.write_line("unexpected")

@test
function no_output():
    match log_message():
        case Ok(_):
            pass
        case Err(_):
            pass
""")
    denied = run("test", "cases.lang", status=1)
    assert "E_TEST" in denied.stderr and "requires I/O" in denied.stderr and "unexpected" not in denied.stdout, denied

    cases.write_text("""type Transform = (Int) -> Int effects []

function offset(n: Int) -> Transform:
    effects []
    return x => x + n

@test
function closure():
    val f = offset(3)
    assert f(4) == 7

@test
function checked_counter():
    var n: UInt[8] = 255
    n += 1
    assert n == 0

@test
function wrapped_counter():
    var n: Wrapping[UInt[8]] = 255
    n += 1
    assert n == 0

@test
function independent_list():
    val original = [1, 2]
    var copy = original
    copy.append(3)
    assert original.length() == 2
    assert copy.length() == 3
""")
    numeric = run("test", "cases.lang", status=1)
    assert "3 passed, 1 failed" in numeric.stdout and "checked_counter" in numeric.stderr, numeric
    limited = run("test", "--list-elements", "2", "cases.lang", status=1)
    assert "2 passed, 2 failed" in limited.stdout and "independent_list" in limited.stderr, limited

    for declaration in ["@test\n@test\nfunction duplicate():", "@entry\n@test\nfunction both():",
                        "@test\nfunction needs(n: Int):", "@test\nfunction generic[T]():",
                        "@test\nfunction returns() -> Bool:", "@test\nstruct Test:"]:
        cases.write_text(declaration + "\n    pass\n")
        assert "E_TEST" in run("check", "cases.lang", status=1).stderr
    cases.write_text("function not_a_test():\n    pass\n")
    empty = run("test", "cases.lang", "suite.lang", status=1)
    assert "no @test" in empty.stderr and "2 passed, 0 failed, 1 invalid files" in empty.stdout, empty
    (root / "package.nlpkg").write_text("package sample\nversion 1.0.0\n")
    run("lock", "package.nlpkg")
    run("test", "--package", "package.nlpkg", "--locked", "suite.lang")

    for flags in [("--aot", "--both"), ("--jit", "--aot"), ("--wall-ms", "250"),
                  ("--jit", "--both"), ("--both", "--both"), ("--jit", "--jit")]:
        result = subprocess.run([cli, "test", *flags, "suite.lang"], cwd=root,
                                text=True, capture_output=True, timeout=10)
        assert result.returncode == 1 and "E_ARGUMENT" in result.stderr, result
