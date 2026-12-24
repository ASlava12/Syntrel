"""Prerelease order, opt-in ranges, lock replay and public API policy."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]


def run(*args, status=0, contains=()):
    result = subprocess.run([cli, *args], capture_output=True, text=True, timeout=30)
    assert result.returncode == status, result
    assert all(text in result.stdout + result.stderr for text in contains), result
    if status == 0:
        assert not result.stderr, result
    return result.stdout


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    for folder in ("before", "after", "app", "catalog"):
        (root / folder).mkdir()
    before = root / "before" / "package.nlpkg"
    after = root / "after" / "package.nlpkg"
    body = "module data\npublic function read(n: Int) -> Int:\n    return n\n"
    old = before.parent / "data.lang"
    new = after.parent / "data.lang"
    old.write_text(body)
    new.write_text(body)

    def publish(path, version):
        path.write_text(f"package meter\nversion {version}\nmodule data\n")

    def compare(first, second, status=0, *messages):
        publish(before, first)
        publish(after, second)
        run("check-release", before, after, status=status, contains=messages)

    order = ["1.0.0-0", "1.0.0-11", "1.0.0-99999999999999999999999999", "1.0.0-A",
             "1.0.0-alpha", "1.0.0-alpha.1", "1.0.0-alpha.beta", "1.0.0-beta",
             "1.0.0-beta.2", "1.0.0-beta.11", "1.0.0-rc.1+build.03", "1.0.0", "1.0.1-alpha"]
    for first, second in zip(order, order[1:]):
        compare(first, second)
        compare(second, first, 3, "version must increase")
    compare("2.0.0-rc.1+x", "2.0.0-rc.1+y", 3, "version must increase")
    compare("2.0.0-01x", "2.0.0-beta-1+001")
    for suffix in ["-", "-01", "-rc.01", "-rc..1", "-.alpha", "-rc.", "-a_b", "-rc+",
                   "-a+build..x", "-a+build+tag", "-β", "-a/b", "-x@1", "-a:1"]:
        compare("1.0.0", "2.0.0" + suffix, 1, "E_PACKAGE")

    new.write_text(body.replace("n: Int", "x: Int").replace("return n", "return x"))
    compare("1.0.0", "1.1.0-rc.1", 3, "minimum major", "BREAK")
    compare("1.0.0", "2.0.0-rc.1", 0, "minimum major", "BREAK")
    compare("2.0.0-rc.1", "2.0.0-rc.2", 0, "minimum later prerelease or final", "BREAK")
    compare("2.0.0-rc.2", "2.0.0", 0, "minimum later prerelease or final", "BREAK")
    compare("2.0.0-rc.1", "2.0.1-rc.1", 3, "minimum major")
    new.write_text(body.replace("return n", "requires n >= 0\n    return n"))
    compare("2.0.0-rc.1", "2.0.0", 4, "REVIEW")

    manifest = root / "app" / "package.nlpkg"
    source = manifest.parent / "main.lang"
    source.write_text("from data import read\nval n = read()\nconsole.write_line(f\"{n}\")?\n")
    lock = manifest.parent / "package.nlpkg.lock"
    opts = ["--package", manifest, source]
    pinned = ["--package", manifest, "--locked", source]

    def require(version):
        manifest.write_text(f"package app\nversion 0.1.0-beta\ndependency meter {version} ../catalog\n")

    def add(version, value):
        folder = root / "catalog" / version
        folder.mkdir()
        publish(folder / "package.nlpkg", version)
        (folder / "data.lang").write_text(f"module data\npublic function read() -> Int:\n    return {value}\n")

    add("1.2.0-rc.2", 2)
    add("1.2.0-rc.10+ci.07", 10)
    add("1.3.0-beta.1", 30)
    for requirement in ("^1.0.0", "~1.2.0", ">=1.0.0,<2.0.0", "<2.0.0", "1.2.0-rc.10",
                        "^1.2.0-rc.11", ">1.2.0-rc.10,<1.3.0"):
        require(requirement)
        run("check", *opts, status=1, contains=("no version",))
    for requirement, expected in [
        ("1.2.0-rc.10+ci.07", 10), ("~1.2.0-rc.1", 10), ("^1.2.0-rc.2", 10),
        (">=1.2.0-rc.1,<2.0.0", 10), (">=1.0.0,<=1.2.0-rc.2", 2), ("<1.2.0-rc.10", 2),
        (">1.2.0-rc.2,<=1.3.0-beta.1", 30)
    ]:
        require(requirement)
        assert run("start", *opts) == f"{expected}\n"
    require("^1.2.0-rc.1")
    run("lock", manifest)
    assert "meter@1.2.0-rc.10+ci.07" in lock.read_text()
    add("1.2.0", 20)
    run("lock", "--check", manifest)
    assert run("start-jit", *pinned) == "10\n"
    run("effects", *pinned, contains=("meter@1.2.0-rc.10+ci.07/data::read",))
    exe = root / "preview"
    run("build", *pinned, exe)
    assert subprocess.check_output([exe], text=True, timeout=10) == "10\n"
    run("lock", manifest)
    assert run("start", *pinned) == "20\n"
    assert "meter@1.2.0-rc" not in lock.read_text()
    lock.unlink()
    require("^1.0.0")
    assert run("start", *opts) == "20\n"
