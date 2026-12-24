"""Large local manifests, dependency graphs, source files and lock replay."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, error=None):
    p = subprocess.run([cli, *args], capture_output=True, text=True, timeout=40)
    assert p.returncode == int(error is not None), (args, p.stderr[:500])
    assert (error in p.stderr if error else not p.stderr), (args, p.stderr[:500])
    return p.stdout


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    app = root / "app"
    app.mkdir()
    manifest = app / "package.nlpkg"
    lock = app / "package.nlpkg.lock"
    source = app / "main.lang"
    strict = ["--package", manifest, "--locked", source]
    source.write_text("from data import read\nfunction value() -> Int:\n    return read()\n")
    header = "package client\nversion 1.0.0\n"
    manifest.write_text(header + "dependency lib 1.0.0 ../1/package.nlpkg\n")

    # More eligible candidates than the old cache size, and a valid
    # solution with more than 128 simultaneous versions of one package.
    count = 1030

    def edge(n):
        return f"dependency lib {n}.0.0 ../{n}/package.nlpkg\n"

    for n in range(1, count + 1):
        folder = root / str(n)
        folder.mkdir()
        (folder / "package.nlpkg").write_text(
            f"package lib\nversion {n}.0.0\nmodule data\n" + (edge(n + 1) if n < count else ""))
        (folder / "data.lang").write_text("public function read() -> Int:\n    return 17\n")
    run("lock", manifest)
    assert lock.read_text().count("\nsource ") == count
    run("lock", "--check", manifest)
    assert run("run", *strict, "value") == "17\n"
    last = root / str(count) / "package.nlpkg"
    with last.open("a") as stream:
        stream.write(edge(1))
    run("lock", manifest, error="cyclic dependency")

    # A broad graph with repeated references must still visit each module
    # just once. The aliases alone make the resulting lock exceed 4 MiB.
    library = root / "1"
    aliases = "".join(f"dependency a{i}{'x' * 4096}=lib 1.0.0 ../1/package.nlpkg\n"
                      for i in range(1025))
    manifest.write_text(header + edge(1) + aliases)
    edges = "".join(f"import leaf as item{i}\n" for i in range(32))
    imports = ""
    modules = "module data\n"
    for i in range(130):
        name = f"unit{i}"
        modules += f"module {name}\n"
        imports += f"import {name}\n"
        (library / f"{name}.lang").write_text(edges + "#" + "x" * 100000 + "\n")
    (library / "leaf.lang").write_text("public function read() -> Int:\n    return 19\n")
    (library / "package.nlpkg").write_text("package lib\nversion 1.0.0\n" + modules)
    data = library / "data.lang"
    data.write_text(imports + "#" + "x" * 4194305 + "\npublic function read() -> Int:\n    return 23\n")
    run("lock", manifest)
    saved = lock.read_bytes()
    assert len(saved) > 4 * 1024**2 and saved.count(b"\nsource ") == 132
    run("lock", "--check", manifest)
    for command in ["run", "jit"]:
        assert run(command, *strict, "value") == "23\n"
    with data.open("a") as stream:
        stream.write("# changed after 4 MiB\n")
    run("check", *strict, error="E_LOCK")
    run("lock", "--check", manifest, error="E_LOCK")
    assert lock.read_bytes() == saved
