"""Ranges constrain local versions. Locks additionally pin the resolved graph and source bytes."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = sys.argv[1]


def run(*args, error=None, message=None):
    r = subprocess.run([cli, *args], text=True, capture_output=True, timeout=30)
    assert r.returncode == (1 if error else 0), r
    assert (error in r.stderr if error else not r.stderr), r
    if message:
        assert message in r.stderr + r.stdout, r
    return r.stdout


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    app = root / "app"
    lib = root / "lib"
    base = root / "base"
    for folder in (app, lib, base):
        folder.mkdir()
    manifest = app / "package.nlpkg"
    lock = app / "package.nlpkg.lock"
    source = app / "main.lang"
    source.write_text("from sensor import read\nfunction value() -> Int:\n    return read()\n")
    dependency = lib / "package.nlpkg"
    (lib / "sensor.lang").write_text("module sensor\nfrom helper import measure\npublic function read() -> Int:\n    return measure()\n")
    (lib / "helper.lang").write_text("module helper\nfrom values import number\npublic function measure() -> Int:\n    return number()\n")
    (base / "package.nlpkg").write_text("package core\nversion 1.0.5\nmodule values\n")
    values = base / "values.lang"
    value_text = "module values\npublic function number() -> Int:\n    return 17\n"
    values.write_text(value_text)
    unused = lib / "unused.lang"
    unused.write_text("module unused\npublic function other() -> Int:\n    return 3\n")
    args = ["--package", manifest]
    strict = [*args, "--locked", source]

    def configure(requirement, version):
        manifest.write_text(f"package app\nversion 0.1.0\ndependency meter {requirement} ../lib/package.nlpkg\n")
        dependency.write_text(f"package meter\nversion {version}\nmodule sensor\nmodule unused\n"
                              "dependency core ~1.0.1 ../base/package.nlpkg\n")

    for requirement, version, ok in [
        ("1.0.0", "1.0.0+build", False),
        ("1.0.0+build", "1.0.0+build", True),
        ("^1.9.9", "1.10.0+build.2", True),
        ("^1.9.9", "1.9.8", False),
        ("^1.0.0", "2.0.0", False),
        ("^0.2.0", "0.2.12", True),
        ("^0.2.0", "0.3.0", False),
        ("^0.0.4", "0.0.4", True),
        ("^0.0.4", "0.0.5", False),
        ("~1.2.3", "1.2.3", True),
        ("~1.2.3", "1.3.0", False),
        (">=1.2.3,<2.0.0", "1.2.3", True),
        (">=1.2.3,<2.0.0", "2.0.0", False),
        (">1.2.3,<=2.0.0", "2.0.0", True),
        (">1.2.3,<=2.0.0", "1.2.3", False),
        (">99999999999999999999.0.0", "100000000000000000000.0.0", True),
    ]:
        configure(requirement, version)
        run("check", *args, source, error=None if ok else "E_PACKAGE")
    for bad in ["^", "~1.0", "^01.0.0", ">=1.0.0,", "=>1.0.0", ">1.0.0,broken", "^1.0.0+build", "<1.0.0+build"]:
        configure(bad, "1.0.0")
        run("check", *args, source, error="expected dependency")
    configure("^1.0.0", "1.1.0")
    run("check", *strict, error="E_LOCK")
    run("lock", "--check", manifest, error="E_LOCK")
    run("emit-object", *args, source, "value", lock, error="E_IO")
    assert not lock.exists()
    run("lock", manifest, message="Updated")
    saved = lock.read_bytes()
    assert str(root).encode() not in saved
    assert b"source meter@1.1.0/helper " in saved
    assert b"source core@1.0.5/values " + hashlib.sha256(values.read_bytes()).hexdigest().upper().encode() in saved
    original = lock.stat()
    run("lock", manifest, message="Verified")
    run("lock", "--check", manifest)
    assert (lock.stat().st_ino, lock.stat().st_mtime_ns) == (original.st_ino, original.st_mtime_ns)
    run("run", *strict, "value", message="17")
    run("jit", *strict, "value", message="17")
    run("emit-object", *strict, "value", lock, error="E_IO")
    assert lock.read_bytes() == saved

    # Regular compilation verifies only used bytes. A full audit also covers unused public modules.
    unused.write_text(unused.read_text() + "\n")
    run("check", *strict)
    run("lock", "--check", manifest, error="E_LOCK")
    unused.write_text(unused.read_text()[:-1])
    source.write_text(source.read_text() + "\n")
    run("lock", "--check", manifest)
    values.write_text(value_text.replace("17", "18"))
    run("check", *args, source, error="E_LOCK", message="core@1.0.5/values")
    run("check", *strict, error="E_LOCK")
    run("lock", "--check", manifest, error="E_LOCK")
    assert lock.read_bytes() == saved
    values.write_text("invalid declaration !")
    run("check", *strict, error="E_LOCK")
    run("lock", manifest, error="error[")
    assert lock.read_bytes() == saved
    values.write_text(value_text.replace("17", "18"))
    run("lock", manifest, message="Updated")
    run("run", *strict, "value", message="18")
    configure("^1.0.0", "1.2.0")
    run("check", *strict, error="E_LOCK", message="package graph")
    run("lock", manifest)
    run("check", *strict)

    # Verify before consulting semantic cache entries, including after a failed request.
    session = subprocess.Popen([cli, "check", *args, "--locked", "--session", source],
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        for index, expected in enumerate([True, False, True]):
            if index == 1:
                values.write_text(value_text)
            if index == 2:
                run("lock", manifest, message="Updated")
            session.stdin.write(("\n" if index else "") + ":resources\n")
            session.stdin.flush()
            for line in session.stdout:
                if line.startswith("{"):
                    report = json.loads(line)
                    assert report["ok"] == expected and report["requests"] == index + 1, report
                    break
            else:
                raise AssertionError("missing session report")
        _, errors = session.communicate(":quit\n", timeout=10)
        assert session.returncode == 1 and errors.count("E_LOCK") == 1, errors
    finally:
        if session.poll() is None:
            session.kill()
            session.wait()

    copy = root / "copy"
    for folder in (app, lib, base):
        shutil.copytree(folder, copy / folder.name)
    run("lock", "--check", copy / "app" / manifest.name)
    run("check", "--package", copy / "app" / manifest.name, "--locked", copy / "app" / source.name)

    lock.write_bytes(lock.read_bytes() + b"bad record\n")
    run("check", *strict, error="invalid source record")
    lock.write_text("not a lock\n")
    run("lock", manifest, error="E_LOCK")
    assert lock.read_text() == "not a lock\n"
    lock.unlink()
    lock.symlink_to(values)
    run("lock", manifest, error="E_LOCK")
    assert values.read_text() == value_text
    assert not list(app.glob("*.tmp-*"))
