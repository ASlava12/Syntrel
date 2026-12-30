"""Test discovery selects roots only, never scripts or imported tests."""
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
                    assert not list(scratch.glob(".syntrel-link*"))
                else:
                    assert result.stderr == p.stderr, (p, result)
        return p

    loops = root / "loops.lsyn"
    loops.write_text("""function answer() -> Int:
    var count = 0
    while true:
        defer:
            count += 1
        if count < 3:
            continue
        while true:
            break
        for i in range(0, 1):
            break
        return count
        break

function with_exit(stop: Bool) -> Int:
    while true:
        if stop:
            break
        return 2
    return 1

@test
function loop_paths():
    assert answer() == 3
    assert with_exit(true) == 1
    assert with_exit(false) == 2
""")
    run("test", loops.name)
    for condition, body in [("true", "if flag:\n            break\n        return 1"),
                            ("flag", "return 1"), ("false", "return 1")]:
        loops.write_text(f"function f(flag: Bool) -> Int:\n    while {condition}:\n        {body}\n")
        assert "E_RETURN" in run("check", loops.name, status=1).stderr
    loops.write_text("function f() -> Int:\n    while true:\n        return 1\n        return false\n")
    assert "E_TYPE" in run("check", loops.name, status=1).stderr

    loops.write_text("""function ready() -> Result[Int, Bool]:
    return Ok(1)
function bad() -> Int:
    val pending = ready()
    while true:
        return 2
""")
    assert "E_MUST_USE" in run("check", loops.name, status=1).stderr

    helpers = root / "helpers.lsyn"
    helpers.write_text("""module helpers
public function twice(value: Int) -> Int:
    return value * 2

@test
function imported_failure():
    assert false
""")
    suite = root / "suite.lsyn"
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
    success = run("test", "suite.lsyn")
    assert success.stdout.splitlines() == ["PASS suite.lsyn first", "PASS suite.lsyn second",
                                         "2 passed, 0 failed, 0 invalid files"], success
    assert not success.stderr, success
    assert "E_ASSERT" in run("start", "suite.lsyn", status=1).stderr
    run("check", "helpers.lsyn")
    failed = run("test", "helpers.lsyn", "suite.lsyn", status=1)
    assert "2 passed, 1 failed" in failed.stdout and "FAIL helpers.lsyn imported_failure" in failed.stderr, failed
    assert "E_ASSERT" in failed.stderr and "assert false" in failed.stderr, failed

    cases = root / "cases.lsyn"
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
    failed = run("test", "--steps", "100", "--trace", "cases.lsyn", status=1)
    assert "E_LIMIT" in failed.stderr and "E_ASSERT" in failed.stderr and "example failure" in failed.stderr, failed
    assert "PASS cases.lsyn later" in failed.stdout and "1 passed, 2 failed" in failed.stdout, failed

    # Each file has its own compiler and test budgets. Completion order must
    # not affect discovery, diagnostics, deduplication or aggregate status.
    roots = ["cases.lsyn", "suite.lsyn", "loops.lsyn", "helpers.lsyn", "./suite.lsyn"]
    for engine in ([], ["--jit"], ["--both"], ["--aot"]):
        base = [cli, "test", *engine, "--trace", "--steps", "100"]
        def report(*options):
            result = subprocess.run([*base, *options, *roots], cwd=root, capture_output=True, timeout=30)
            assert result.returncode == 1, result
            assert b"3 passed, 3 failed, 1 invalid files" in result.stdout, result
            assert b"ERROR loops.lsyn" in result.stderr and b"FAIL cases.lsyn bad" in result.stderr, result
            return result.stdout, result.stderr
        serial = report()
        assert report("--jobs", "3") == serial
        assert report("--jobs", "1") == serial
    for options in (["--jobs"], ["--jobs", "0"], ["--jobs", "65"], ["--jobs", "-2"],
                    ["--jobs", "2x"], ["--jobs", "1", "--jobs", "2"]):
        result = subprocess.run([cli, "test", *options], cwd=root, capture_output=True, timeout=10)
        assert result.returncode != 0 and b"E_ARGUMENT" in result.stderr and b"--jobs" in result.stderr, result

    # Each deadline includes process startup. Leave headroom for the two
    # finite tests under parallel builds, and identify the exact timeout.
    timeout = subprocess.run([cli, "test", "--aot", "--wall-ms", "1500", "--steps", "1000000000000",
                              "cases.lsyn"], cwd=root, text=True, capture_output=True, timeout=15)
    assert timeout.returncode == 1 and timeout.stderr.count("timed out") == 1, timeout
    assert "FAIL cases.lsyn runaway\nerror[E_LIMIT]: native test timed out" in timeout.stderr, timeout
    assert "FAIL cases.lsyn bad" in timeout.stderr and "E_ASSERT" in timeout.stderr, timeout
    assert "example failure" in timeout.stderr and "PASS cases.lsyn later" in timeout.stdout, timeout
    assert not list(scratch.glob(".syntrel-link*"))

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
    denied = run("test", "cases.lsyn", status=1)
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
    numeric = run("test", "cases.lsyn", status=1)
    assert "3 passed, 1 failed" in numeric.stdout and "checked_counter" in numeric.stderr, numeric
    limited = run("test", "--list-elements", "2", "cases.lsyn", status=1)
    assert "previous value used here" in limited.stderr and "cases.lsyn:29:" in limited.stderr, limited
    assert "2 passed, 2 failed" in limited.stdout and "independent_list" in limited.stderr, limited

    for declaration in ["@test\n@test\nfunction duplicate():", "@entry\n@test\nfunction both():",
                        "@test\nfunction needs(n: Int):", "@test\nfunction generic[T]():",
                        "@test\nfunction returns() -> Bool:", "@test\nstruct Test:"]:
        cases.write_text(declaration + "\n    pass\n")
        assert "E_TEST" in run("check", "cases.lsyn", status=1).stderr
    cases.write_text("function not_a_test():\n    pass\n")
    empty = run("test", "cases.lsyn", "suite.lsyn", status=1)
    assert "no @test" in empty.stderr and "2 passed, 0 failed, 1 invalid files" in empty.stdout, empty
    (root / "package.nlpkg").write_text("package sample\nversion 1.0.0\n")
    run("lock", "package.nlpkg")
    run("test", "--package", "package.nlpkg", "--locked", "suite.lsyn")

    assert "no test directory" in run("test", status=1).stderr
    assert "project root" in run("--help", "test").stdout
    nearby = root / "nearby_test.lsyn"
    nearby.write_text("@test\nfunction nearby():\n    assert true\n")
    (root / "another_test.lsyn").write_text("@test\nfunction another():\n    assert true\n")
    unrelated = root / "other project"
    unrelated.mkdir()
    (unrelated / "skip_test.lsyn").write_text("@test\nfunction skipped():\n    assert false\n")
    if os.name != "nt":
        (root / "alias_test.lsyn").symlink_to(unrelated / "skip_test.lsyn")
    flat = run("test").stdout
    assert "2 passed, 0 failed" in flat and flat.index("another") < flat.index("nearby"), flat
    assert "1 passed" in run("test", nearby).stdout
    # A package can be selected from a directory with its own failing tests.
    selected = subprocess.run([cli, "test", "--package", root / "package.nlpkg", "--locked"],
                              cwd=unrelated, capture_output=True, text=True, timeout=15)
    assert selected.returncode == 0 and "2 passed" in selected.stdout, selected
    tests = root / "tests"
    tests.touch()
    assert "no test directory" in run("test", status=1).stderr
    tests.unlink()
    tests.mkdir()
    assert "no *_test.lsyn" in run("test", status=1).stderr
    (tests / "helper.lsyn").write_text("@test\nfunction skipped():\n    assert false\n")
    assert "no *_test.lsyn" in run("test", "tests", status=1).stderr
    nested = tests / "nested"
    nested.mkdir()
    (nested / "b_test.lsyn").write_text("@test\nfunction second():\n    assert true\n")
    (tests / "a_test.lsyn").write_text("@test\nfunction first():\n    assert true\n")
    if os.name != "nt":
        (tests / "cycle").symlink_to(tests, target_is_directory=True)
        (tests / "alias_test.lsyn").symlink_to(tests / "helper.lsyn")
    discovered = run("test").stdout
    assert "2 passed, 0 failed" in discovered and discovered.index("first") < discovered.index("second")
    assert run("test", "tests", "./tests/a_test.lsyn", "tests/nested").stdout == discovered
    assert "2 passed" in run("test", "--package", "package.nlpkg", "--locked").stdout

    for flags in [("--aot", "--both"), ("--jit", "--aot"), ("--wall-ms", "250"),
                  ("--jit", "--both"), ("--both", "--both"), ("--jit", "--jit")]:
        result = subprocess.run([cli, "test", *flags, "suite.lsyn"], cwd=root,
                                text=True, capture_output=True, timeout=10)
        assert result.returncode == 1 and "E_ARGUMENT" in result.stderr, result

# Standalone tests share a logical module graph with the project's src/.
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    scratch = root / "scratch"
    scratch.mkdir()
    os.environ["TMPDIR"] = str(scratch)
    tests, src = root / "tests", root / "src"
    tests.mkdir()
    src.mkdir()
    suite = tests / "suite.lsyn"
    helper = tests / "helper.lsyn"
    helper.write_text("""module helper
from core import answer
public function expected() -> Int:
    return answer()
""")
    core = src / "core.lsyn"
    core.write_text("""module core
public function answer() -> Int:
    return 42
@test
function skipped():
    assert false
""")
    app = src / "app.lsyn"
    app.write_text("""module app
from core import answer
public function value() -> Int:
    return answer()
""")
    body = """from helper import expected
from app import value
@test
function same():
    assert value() == expected()
"""
    suite.write_text(body)
    run("check", suite)
    assert "1 passed, 0 failed" in run("test", suite).stdout
    suite.write_text(body.replace("@test\n", ""))
    assert "E_IMPORT" in run("check", suite, status=1).stderr
    suite.write_text(body)
    # Nested suites see local fixtures, shared test helpers and src modules.
    nested = tests / "unit" / "math"
    nested.mkdir(parents=True)
    (nested / "fixture.lsyn").write_text("module fixture\npublic function sample() -> Int:\n    return 42\n")
    nested_suite = nested / "math_test.lsyn"
    nested_body = "from fixture import sample\n" + body + "    assert value() == sample()\n"
    nested_suite.write_text(nested_body)
    assert "1 passed" in run("test").stdout
    run("check", nested_suite)
    nested_suite.write_text(nested_body.replace("@test\n", ""))
    assert "E_IMPORT" in run("check", nested_suite, status=1).stderr
    nested_suite.write_text(nested_body)
    local_helper = nested / "helper.lsyn"
    local_helper.write_text(helper.read_text())
    conflict = run("check", nested_suite, status=1).stderr
    assert "ambiguous module 'helper'" in conflict and "tests/helper.lsyn" in conflict and "math/helper.lsyn" in conflict
    local_helper.unlink()
    real = app.read_text()
    app.write_text(real.replace("from core import answer", "from fixture import sample").replace("answer()", "sample()"))
    assert "cannot import test module 'fixture'" in run("check", nested_suite, status=1).stderr
    app.write_text(real)
    # A nested project uses its own nearest tests directory.
    inner = nested / "tests"
    inner.mkdir()
    inner_suite = inner / "isolated.lsyn"
    inner_suite.write_text(body)
    assert "E_IMPORT" in run("check", inner_suite, status=1).stderr
    collision = tests / "app.lsyn"
    collision.write_text("from app import value\n@test\nfunction same():\n    assert value() == 42\n")
    error = run("check", collision, status=1).stderr
    assert "tests/app.lsyn" in error and "src/app.lsyn" in error and "E_IMPORT" in error, error
    collision.unlink()
    duplicate = tests / core.name
    duplicate.write_text(core.read_text())
    error = run("check", suite, status=1).stderr
    assert "E_IMPORT" in error and "tests/core.lsyn" in error and "src/core.lsyn" in error, error
    duplicate.unlink()
    real = app.read_text()
    app.write_text(real.replace("from core import answer", "from helper import expected").replace("answer()", "expected()"))
    for source in (body, body.replace("from helper import expected\n", "").replace("expected()", "42")):
        suite.write_text(source)
        error = run("check", suite, status=1).stderr
        assert "E_IMPORT" in error and "cannot import test module 'helper'" in error, error
    app.write_text(real)
    suite.write_text(body)
    external = root / core.name
    core.rename(external)
    core.symlink_to(external)
    assert "outside the root source directory" in run("check", suite, status=1).stderr
    core.unlink()
    external.rename(core)
    src.rename(root / "external")
    src.symlink_to(root / "external", target_is_directory=True)
    assert "E_IMPORT" in run("check", suite, status=1).stderr

# A direct, explicitly public reader is a hint, never a visibility bypass.
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    library, client = root / "model.lsyn", root / "client.lsyn"
    original = """module model
public struct Card:
    module label: Text
    invariant not label.is_empty()

extend Card:
    public function create(label: Text) -> Result[Self, ConstructionError]:
        return Card.try_create(label)

    public function title(borrow self: Self) -> Text:
        return self.label
"""
    library.write_text(original)
    client.write_text("""from model import Card
function read(borrow card: Card) -> Text:
    return card.label
""")
    error = run("check", client, status=1).stderr
    assert "E_VISIBILITY" in error and ".title()" in error, error
    for change in (original.replace("public function title", "function title"),
                   original.replace("return self.label", 'return self.label + "!"'),
                   original + "\n    public function other(borrow self: Self) -> Text:\n        return self.label\n"):
        library.write_text(change)
        error = run("check", client, status=1).stderr
        assert "E_VISIBILITY" in error and ".title()" not in error and ".other()" not in error, error
    library.write_text(original)
    for call in ('Card("text")', 'Card.try_create("text")'):
        client.write_text(f"from model import Card\nignore {call}\n")
        error = run("check", client, status=1).stderr
        assert "E_VISIBILITY" in error and ".title()" not in error, error
    client.write_text("""from model import Card
assert Card.create("") == Err(ConstructionError.InvariantViolation)
assert match Card.create("hello"):
    case Ok(card):
        card.title() == "hello"
    case Err(_):
        false
""")
    run("start", client)
    library.write_text("""module model
public struct Box[T]:
    module item: T
extend[T] Box[T]:
    public function value(borrow self: Self) -> T:
        return self.item
""")
    client.write_text("from model import Box\nfunction read(borrow b: Box[Int]) -> Int:\n    return b.item\n")
    error = run("check", client, status=1).stderr
    assert "E_VISIBILITY" in error and ".value()" in error, error
