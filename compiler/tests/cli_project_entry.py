"""Project entry selection across CLI drivers and persistent sessions."""
import subprocess
import sys
import tempfile
from pathlib import Path

cli = Path(sys.argv[1]).resolve()


def run(*args, cwd=None, status=0, stdin=""):
    result = subprocess.run([cli, *args], cwd=cwd or root, text=True, input=stdin,
                            capture_output=True, timeout=20)
    assert result.returncode == status, (args, result)
    return result.stdout + result.stderr


with tempfile.TemporaryDirectory() as work:
    base = Path(work)
    root = base / "sample project"
    src = root / "src"
    src.mkdir(parents=True)
    tests = root / "tests"
    tests.mkdir()
    main = src / "main.lsyn"
    fallback = root / "main.lsyn"
    fallback.write_text('console.write_line("root")?\n')
    (src / "helper.lsyn").write_text("module helper\npublic function answer() -> Int:\n    return 42\n")
    main.write_text('''from helper import answer
@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    stdout.write_line(f"src {answer()}")?
    for arg in args:
        stdout.write_line(arg)?
    return Ok(ExitStatus(0))
''')
    (tests / "helper_test.lsyn").write_text('''from helper import answer
@test
function use_helper():
    assert answer() == 42
''')
    run("check")
    run("check", "--trace")
    option_file = root / "--trace"
    option_file.write_text('console.write_line("file")?\n')
    assert run("start", "--", "--trace") == "file\n"
    assert "src/main.lsyn" in run("--help", "start")
    run("check", "--trace", root, cwd=base)
    run("test", "--both")
    for driver in ("start", "start-jit"):
        assert run(driver) == "src 42\n"
        assert run(driver, ".", "--help", "--steps", "2", "") == "src 42\n--help\n--steps\n2\n\n"
        assert run(driver, "--", fallback) == "root\n"
        assert "E_LIMIT" in run(driver, "--steps", "1", status=1)
        run(driver, "--", status=2)
    exe = base / "my app"
    run("build", root, exe, cwd=base)
    assert subprocess.check_output([exe], text=True) == "src 42\n"
    run("build", ".", status=2)
    original = main.read_text()
    run("build", ".", main, status=1)
    assert main.read_text() == original
    run("build", "--session", ".", exe, stdin=":quit\n")
    with subprocess.Popen([cli, "check", "--session"], cwd=root, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as session:
        assert session.stdout.readline().startswith("OK")
        main.unlink()
        fallback.write_text("invalid source syntax\n")
        out, err = session.communicate("\n:quit\n", timeout=10)
        assert session.returncode == 1 and "main.lsyn" in err, (out, err)
    fallback.write_text('console.write_line("root")?\n')
    assert run("start") == "root\n"
    missing = run("check", cwd=tests, status=1)
    assert "E_IO" in missing and "src/main.lsyn" in missing and "or main.lsyn" in missing
    sibling = base / "sample project copy"
    sibling.mkdir()
    other = sibling / "main.lsyn"
    other.write_text('console.write_line("other")?\n')
    main.symlink_to(other)
    assert "outside the project" in run("check", status=1)
    main.unlink()
    main.mkdir()
    assert "E_IO" in run("start", status=1)
    main.rmdir()
    outside = base / "main.lsyn"
    main.symlink_to(outside)
    assert "E_IO" in run("check", status=1)
    outside.write_text('console.write_line("outside")?\n')
    assert "outside the project" in run("start", status=1)
    assert run("start", main) == "outside\n"
    main.unlink()
    main.symlink_to(fallback)
    assert run("start") == "root\n"
    main.unlink()
    src.rename(root / "old")
    src.touch()
    assert run("start") == "root\n"
    src.unlink()
    manifest = root / "package.nlpkg"
    manifest.write_text("package sample\nversion 1.0.0\n")
    run("lock", manifest, cwd=base)
    package = ["--package", manifest, "--locked"]
    for driver in ("start", "start-jit"):
        assert run(driver, *package, cwd=base) == "root\n"
    assert run("check", *package, "--session", cwd=base, stdin="\n:quit\n").count("OK") == 2

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    assert "syntrel init" in run("--help")
    assert "main.lsyn" in run("--help", "init")
    for args in (("",), ("--unknown",), ("one", "two")):
        assert "syntrel init" in run("init", *args, status=2)
    assert not list(root.iterdir())
    assert "syntrel init" in run("start", status=1)
    note = root / "notes"
    note.write_text("keep")
    assert "syntrel start" in run("init")
    main = root / "main.lsyn"
    assert set(root.iterdir()) == {main, note} and note.read_text() == "keep"
    run("check")
    for mode in ("start", "start-jit"):
        assert run(mode) == "Hello, World!\n"
    main.write_text("my program")
    assert "already exists" in run("init", status=1)
    assert main.read_text() == "my program"
    assert "E_IO" in run("init", note, status=1)
    nested = Path("мой проект") / "first"
    run("init", nested)
    assert run("start", nested) == "Hello, World!\n"
    app = root / "app"
    run("build", nested, app)
    assert subprocess.check_output([app]) == b"Hello, World!\n"
    for entry in ("src/main.lsyn", "main.lsyn"):
        with tempfile.TemporaryDirectory() as directory:
            project = Path(directory)
            candidate = project / entry
            candidate.parent.mkdir(exist_ok=True)
            candidate.symlink_to(note)
            assert "already exists" in run("init", project, status=1)
            assert note.read_text() == "keep"
            candidate.unlink()
            candidate.symlink_to(project / "missing")
            assert "already exists" in run("init", project, status=1)
            assert candidate.is_symlink() and not (project / "missing").exists()
            candidate.unlink()
            candidate.touch()
            assert "already exists" in run("init", project, status=1)
            assert list(project.rglob("*.lsyn")) == [candidate] and not candidate.read_bytes()

    # Two initializers may race after checking the directory. Only one
    # should ever claim to have created the file.
    race = root / "race"
    with subprocess.Popen([cli, "init", race], stdout=subprocess.PIPE, stderr=subprocess.PIPE) as first:
        second = subprocess.run([cli, "init", race], capture_output=True, timeout=10)
        first.communicate(timeout=10)
        assert sorted([first.returncode, second.returncode]) == [0, 1]
    assert run("start", race) == "Hello, World!\n"
