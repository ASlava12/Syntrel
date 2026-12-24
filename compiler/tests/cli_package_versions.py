"""Imports are bound to a concrete version before HIR or session caching."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

cli = sys.argv[1]
example = Path(__file__).resolve().parents[2] / "examples" / "packages" / "compare"


def run(*args, status=0, messages=()):
    result = subprocess.run([cli, *args], text=True, capture_output=True, timeout=30)
    assert result.returncode == status, result
    assert all(message in result.stdout + result.stderr for message in messages), result
    if status == 0:
        assert not result.stderr, result
    return result.stdout


with tempfile.TemporaryDirectory() as work:
    root = Path(work)

    def verify(directory, expected):
        options = ["--package", directory / "package.nlpkg", directory / "main.lang"]
        for command in ["start", "start-jit"]:
            assert run(command, *options) == expected
        binary = root / "comparison"
        run("build", *options, binary)
        assert subprocess.check_output([binary], text=True, timeout=10) == expected

    verify(example, "v1 accepted 101\nv2 rejected 101\n")

    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def package(name, version, path, directives):
        return write(root / path / "package.nlpkg", f"package {name}\nversion {version}\n{directives}")

    for n in (1, 2):
        folder = f"lib{n}"
        package("demo.meter", f"{n}.0.0", folder, "module data\n")
        write(root / folder / "internal.lang", f"""module internal
public function multiplier() -> Int:
    return {n}
""")
        write(root / folder / "data.lang", """module data
from internal import multiplier

public struct Reading:
    value: Int

public function measure(value: Int) -> Reading:
    return Reading(value * multiplier())

public function number(value: Reading) -> Int:
    return value.value
""")
        # No alias needed when the two versions are reached transitively.
        package(f"adapter{n}", "1.0.0", f"adapter{n}",
                f"module adapter{n}\ndependency demo.meter {n}.0.0 ../{folder}/package.nlpkg\n")
        write(root / f"adapter{n}" / f"adapter{n}.lang", f"""module adapter{n}
import data
public function sample(n: Int) -> data.Reading:
    return data.measure(n)
public function read(value: data.Reading) -> Int:
    return data.number(value)
""")

    edges = "".join(f"dependency adapter{n} 1.0.0 ../adapter{n}/package.nlpkg\n" for n in (1, 2))
    manifest = package("demo", "1.0.0", "client", edges)
    main = write(manifest.parent / "main.lang", """import adapter1
import adapter2

val first = adapter1.read(adapter1.sample(12))
val second = adapter2.read(adapter2.sample(12))
console.write_line(f"{first} {second}")?
""")
    verify(manifest.parent, "12 24\n")
    args = ["--package", manifest, main]
    names = ("demo.meter@1.0.0/data::Reading", "demo.meter@2.0.0/data::Reading")
    write(main, main.read_text().replace("adapter2.read(adapter2.", "adapter2.read(adapter1."))
    run("check", *args, status=1, messages=("E_TYPE", *names))
    # Reordering imports must not change visibility or type identity.
    write(main, main.read_text().replace("import adapter1\nimport adapter2", "import adapter2\nimport adapter1"))
    run("check", *args, status=1, messages=("E_TYPE", *names))

    aliases = ("dependency old=demo.meter 1.0.0 ../lib1/package.nlpkg\n"
               "dependency other=demo.meter 1.0.0 ../lib1/package.nlpkg\n"
               "dependency latest=demo.meter 2.0.0 ../lib2/package.nlpkg\n")
    package("demo", "1.0.0", "client", edges + aliases)
    direct = """from old.data import measure
from other.data import number
import latest.data as current
import adapter1
function sample() -> Int:
    return number(measure(1)) + number(adapter1.sample(2)) + current.number(current.measure(3))
"""
    write(main, direct)
    assert run("run", *args, "sample") == "9\n"
    assert run("jit", *args, "sample") == "9\n"
    effects = run("effects", *args)
    assert effects.count("demo.meter@1.0.0/data::measure:") == 1, effects
    assert effects.count("demo.meter@2.0.0/data::measure:") == 1, effects
    write(main, direct.replace("other.data", "latest.data"))
    run("check", *args, status=1, messages=("E_TYPE", *names))
    write(main, direct.replace("old.data", "old.internal"))
    run("check", *args, status=1, messages=("E_IMPORT", "old.internal"))
    write(main, direct)
    for invalid in ("std", "", "a.b", "123", "b=c"):
        package("demo", "1.0.0", "client", aliases.replace("old=", invalid + "="))
        run("check", *args, status=1, messages=("E_PACKAGE",))
    package("demo", "1.0.0", "client", aliases.replace("latest=", "old="))
    run("check", *args, status=1, messages=("duplicate dependency",))

    # Capture both the library and its resolved import edges for --client.
    releases = []
    for n in (1, 2):
        prefix = "previous" if n == 1 else "updated"
        dep = f"dependency {prefix}=demo.meter {n}.0.0 ../lib{n}/package.nlpkg\n"
        release = package("api", f"1.0.{n}", f"api{n}", "module service\ncomponent service.read\n" + dep)
        write(release.parent / "service.lang", f"""module service
import {prefix}.data as sensor
public function read() -> sensor.Reading:
    return sensor.measure(1)
""")
        releases.append(release)
    consumer = write(root / "test.lang", "from service import read\nval reading = read()\n")
    run("check-release", *releases, "--client", "service", consumer, status=3,
        messages=("CLIENT checked", "BREAK service::read", "BREAK component service::read", *names, "minimum major"))
    # Changing only the import alias must not alter a public or binary contract.
    write(releases[1], releases[1].read_text().replace("2.0.0 ../lib2", "1.0.0 ../lib1"))
    run("check-release", *releases, "--client", "service", consumer, messages=("minimum patch",))

    # Swap only the manifest edges. Both builds see the exact same source
    # bytes, canonical filenames and set of loaded versions.
    swap = root / "swap"
    def bind(left, right):
        package("swap", "1.0.0", "swap",
                f"dependency a=demo.meter {left}.0.0 ../lib{left}/package.nlpkg\n"
                f"dependency b=demo.meter {right}.0.0 ../lib{right}/package.nlpkg\n")

    script = write(swap / "main.lang", """import a.data as first
import b.data as second
val a = first.number(first.measure(1))
val b = second.number(second.measure(1))
console.write_line(f"{a}{b}")?
""")
    binary = swap / "app"
    bind(1, 2)
    session = subprocess.Popen([cli, "build", "--package", swap / "package.nlpkg", "--session", script, binary],
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        for index, (left, right) in enumerate([(1, 2), (2, 1), (2, 2), (1, 2), (1, 2)]):
            if index:
                bind(left, right)
            session.stdin.write(("\n" if index else "") + ":resources\n")
            session.stdin.flush()
            for line in session.stdout:
                if line.startswith("{"):
                    report = json.loads(line)
                    assert report["ok"], report
                    break
            else:
                raise AssertionError("missing session report")
            output = subprocess.check_output([binary], text=True, timeout=10)
            assert output == f"{left}{right}\n", (index, output, report)
            if index == 4:
                assert report["published_bytes"] == 0, report
        _, errors = session.communicate(":quit\n", timeout=10)
        assert session.returncode == 0 and not errors, errors
    finally:
        if session.poll() is None:
            session.kill()
            session.wait()
