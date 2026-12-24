"""Catalog resolution, graph-wide version sharing and lock replay."""
from pathlib import Path
from random import Random
import shutil
import subprocess
import sys
import tempfile

cli = sys.argv[1]


def run(*args, error=None):
    p = subprocess.run([cli, *args], text=True, capture_output=True, timeout=30)
    assert p.returncode == (1 if error else 0), p
    assert (error in p.stderr if error else not p.stderr), p
    return p.stdout


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    app = root / "app"
    app.mkdir()
    manifest = app / "package.nlpkg"
    lock = app / "package.nlpkg.lock"
    source = app / "main.lang"
    current = ["--package", manifest, source]
    strict = ["--package", manifest, "--locked", source]

    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def candidate(package, version, result, deps="", module="data"):
        directory = root / package / version
        write(directory / "package.nlpkg", f"package {package}\nversion {version}\nmodule {module}\n" + deps)
        write(directory / f"{module}.lang", f"module {module}\npublic function read() -> Int:\n    return {result}\n")
        return directory

    def configure(deps):
        write(manifest, "package client\nversion 1.0.0\n" + deps)

    write(source, "from data import read\nfunction value() -> Int:\n    return read()\n")
    for version, number in [("1.10.0", 10), ("2.0.0", 20), ("1.9.9", 9)]:
        candidate("meter", version, number)
    (root / "meter" / "notes").mkdir()
    (root / "meter" / "1.22.0").write_text("a file, not a directory")
    configure("dependency meter ^1.0.0 ../meter\n")
    assert run("run", *current, "value") == "10\n"
    assert not lock.exists()
    run("lock", manifest)
    original = lock.read_bytes()
    stamp = lock.stat().st_mtime_ns
    assert b"dependency client@1.0.0 meter meter@1.10.0\n" in original
    assert b"1.9.9" not in original
    newer = candidate("meter", "1.11.0", 11)
    assert run("jit", *strict, "value") == "10\n"
    assert run("run", *current, "value") == "10\n"
    run("lock", "--check", manifest)
    assert lock.read_bytes() == original and lock.stat().st_mtime_ns == stamp
    # Locked resolution never picks another available version, even if the pinned one disappears.
    shutil.rmtree(root / "meter" / "1.10.0")
    run("check", *strict, error="pinned package")
    run("lock", "--check", manifest, error="E_LOCK")
    assert lock.read_bytes() == original
    run("lock", manifest)
    assert run("run", *strict, "value") == "11\n"
    lock.unlink()
    # Fall back from an invalid transitive graph. The selected lock omits all failed branches.
    candidate("meter", "1.12.0", 12, "dependency missing 1.0.0 ../../missing/package.nlpkg\n")
    candidate("meter", "1.13.0", 13, "dependency meter ^1.13.0 ..\n")
    run("lock", manifest)
    assert b"1.11.0" in lock.read_bytes() and b"1.12.0" not in lock.read_bytes()
    lock.unlink()
    configure("dependency meter ^3.0.0 ../meter\n")
    run("lock", manifest, error="no version")
    assert not lock.exists()
    configure("dependency meter 1.12.0 ../meter\n")
    run("check", *current, error="cannot open package manifest")
    configure("dependency meter 1.13.0 ../meter\n")
    run("check", *current, error="cyclic dependency")

    # The version in a catalog manifest must agree with the directory.
    newer.rename(root / "meter" / "3.0.0")
    configure("dependency meter ^3.0.0 ../meter\n")
    run("lock", manifest, error="catalog version")
    candidate("meter", "4.0.0+b", 42)
    candidate("meter", "4.0.0+a", 41)
    configure("dependency meter ^4.0.0 ../meter\n")
    assert run("run", *current, "value") == "41\n"
    configure("dependency meter 4.0.0+b ../meter\n")
    assert run("run", *current, "value") == "42\n"

    # Two independent adapter packages have an overlapping range. The higher
    # version of core is valid for only one of them. Use the highest common one.
    candidate("core", "1.1.0", 1)
    candidate("core", "1.2.0", 2)
    candidate("core", "1.3.0", 3)
    candidate("core", "2.0.0", 4)

    def adapter(name, version, requirement):
        directory = candidate(name, version, 0, f"dependency core {requirement} ../../core\n", name)
        write(directory / f"{name}.lang",
              f"module {name}\nimport data\npublic function number() -> Int:\n    return data.read()\n")

    adapter("alpha", "1.0.0", "^1.0.0")
    adapter("beta", "1.0.0", "<1.3.0")
    configure("dependency beta ^1.0.0 ../beta\ndependency alpha ^1.0.0 ../alpha\n")
    write(source, """import alpha
import beta
function value() -> Int:
    return alpha.number() * 10 + beta.number()
""")
    assert run("run", *current, "value") == "22\n"
    run("lock", manifest)
    assert lock.read_text().count(" core core@1.2.0\n") == 2
    assert lock.read_text().count("manifest core@") == 1
    adapter("beta", "1.1.0", "^2.0.0")
    assert run("run", *strict, "value") == "22\n"
    # A lower adapter version permits sharing and is preferred over a split.
    run("lock", manifest)
    assert run("run", *strict, "value") == "22\n"
    lock.unlink()
    configure("dependency beta ^1.1.0 ../beta\ndependency alpha ^1.0.0 ../alpha\n")
    run("lock", manifest)
    assert lock.read_text().count("manifest core@") == 2
    assert run("jit", *strict, "value") == "34\n"

    # A fixed split cannot be improved by enumerating the product of unrelated options.
    lock.unlink()
    deps = "dependency left=core 1.1.0 ../core\ndependency right=core 2.0.0 ../core\n"
    for index in range(18):
        name = f"z{index}"
        for version in ("1.0.0", "1.1.0"):
            candidate(name, version, 0, module=name)
        deps += f"dependency {name} ^1.0.0 ../{name}\n"
    configure(deps)
    run("lock", manifest)
    assert "manifest z17@1.1.0 " in lock.read_text()

    # Compare against an independent exhaustive enumeration on small DAGs.
    # Every version can have a different set of outgoing requirements.
    rng = Random(262)
    names = "abcde"

    def directives(requirements, prefix):
        lines = []
        for name, options in requirements.items():
            version = "<3.0.0" if len(options) == 2 else f"{options[0]}.0.0"
            lines.append(f"dependency {name} {version} {prefix}{name}\n")
        return "".join(lines)

    def minimum_splits(tasks, selected):
        if not tasks:
            return len(selected) - len({name for name, _ in selected})
        name, options = tasks[0]
        costs = []
        for version in options:
            key = name, version
            extra = [] if key in selected else list(edges[key].items())
            costs.append(minimum_splits(extra + tasks[1:], selected | {key}))
        return min(costs)

    for index in range(80):
        edges = {}
        for pos, name in enumerate(names):
            for version in (1, 2):
                requirements = {other: rng.choice([(1, 2), (1,), (2,)])
                                for other in names[pos+1:] if rng.random() < 0.45}
                edges[name, version] = requirements
                candidate(name, f"{version}.0.0", version, directives(requirements, "../../"), name)
        direct = {name: rng.choice([(1, 2), (1, 2), (1,), (2,)]) for name in names[:3]}
        configure(directives(direct, "../"))
        expected = minimum_splits(list(direct.items()), set())
        run("lock", manifest)
        packages = [line.split()[1] for line in lock.read_text().splitlines() if line.startswith("manifest ")]
        actual = len(packages) - len({p.split("@")[0] for p in packages})
        assert actual == expected, (index, actual, expected, edges, direct)
