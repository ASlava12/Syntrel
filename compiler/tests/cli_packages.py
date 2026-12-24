"""One local package graph across the source loader, execution modes and release checks."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

cli = sys.argv[1]
example = Path(__file__).resolve().parents[2] / "examples" / "packages" / "monitor"


def run(*args, error=None, output=None, stdin=""):
    result = subprocess.run([cli, *args], input=stdin, text=True, capture_output=True, timeout=30)
    assert result.returncode == (1 if error else 0), result
    assert (error in result.stderr if error else not result.stderr), result
    if output is not None:
        assert output in result.stdout, result
    return result.stdout


with tempfile.TemporaryDirectory() as work:
    root = Path(work)

    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def manifest(directory, name, declarations="", version="1.0.0"):
        return write(root / directory / "package.nlpkg", f"package {name}\nversion {version}\n{declarations}")

    example_args = ["--package", example / "package.nlpkg", example / "main.lang"]
    for command in ["start", "start-jit"]:
        run(command, *example_args, output="Remaining: 16\n")
    binary = root / "monitor"
    run("build", *example_args, binary)
    assert subprocess.check_output([binary], text=True, timeout=10) == "Remaining: 16\n"

    if sys.platform in ("darwin", "linux"):
        bundle = root / "profiles"
        run("build-bundle", *example_args[:2], bundle, "monitor=" + str(example_args[2]))
        assert subprocess.check_output([bundle / "run", "monitor"], text=True, timeout=10) == "Remaining: 16\n"
        component = root / "remaining.nlang"
        run("build-component", *example_args, "remaining", component)
        run("check-component", *example_args, "remaining", component, output="OK:")
        run("run-component", *example_args, "remaining", component, "92", output="8\n")

    # Diamond graph with a private helper in the common leaf and a space in its path.
    leaf = manifest("shared lib", "shared", "module math.scale\n", "2.0.0+local")
    helper = write(leaf.parent / "internal.lang", """module internal
public function factor() -> Int:
    return 3
""")
    write(leaf.parent / "math" / "scale.lang", """module math.scale
from internal import factor
public function scale(value: Int) -> Int:
    return value * factor()
""")
    dep = "dependency shared 2.0.0+local ../shared lib/package.nlpkg\n"
    for package in ["left", "right"]:
        manifest(package, package, f"module {package}\n" + dep)
        write(root / package / f"{package}.lang", f"""module {package}
from math.scale import scale
public function compute(n: Int) -> Int:
    return scale(n)
""")
    edges = "dependency left 1.0.0 ../left/package.nlpkg\ndependency right 1.0.0 ../right/package.nlpkg\n"
    app = manifest("app", "demo", edges)
    body = """import left
import right
function answer() -> Int:
    return left.compute(2) + right.compute(4)
"""
    main = write(app.parent / "src" / "main.lang", body)
    opts = ["--package", app]
    for command in ["run", "jit"]:
        run(command, *opts, main, "answer", output="18\n")
    run("check", main, error="E_IMPORT")
    run("check", *opts, "--session", main, stdin="\n:quit\n", output="reused, 0 checked")
    run("check", *opts, helper, error="outside package")
    run("check", *opts, main, output="OK:")
    # Manifest and source files must survive output aliases.
    for target in [leaf, app, helper]:
        original = target.read_bytes()
        run("emit-object", *opts, main, "answer", target, error="E_IO")
        assert original == target.read_bytes()
    write(main, "from math.scale import scale\n" + body)
    run("check", *opts, main, error="E_IMPORT")
    write(main, body)
    shadow = write(app.parent / "left.lang", "module left\n")
    run("check", *opts, main, error="conflicts with dependency")
    shadow.unlink()
    # Existing modules cannot bypass visibility through the name cache.
    right = root / "right" / "right.lang"
    previous = right.read_text()
    write(right, previous.replace("from math.scale import scale", "from left import compute as scale"))
    run("check", *opts, main, error="cannot load module 'left'")
    write(right, previous)
    manifest("right", "right", "module right\n" + dep.replace("+local", ""))
    run("check", *opts, main, error="requires shared 2.0.0")
    manifest("right", "right", "module right\n" + dep.replace("dependency shared", "dependency other"))
    run("check", *opts, main, error="requires other")
    manifest("right", "right", "module right\n" + dep.replace("shared lib", "missing"))
    run("check", *opts, main, error="E_IO")
    manifest("right", "right", "module right\ndependency demo 1.0.0 ../app/package.nlpkg\n")
    run("check", *opts, main, error="cyclic dependency")
    manifest("copy", "shared", "module math.scale\n", "2.0.0+local")
    manifest("right", "right", "module right\n" + dep.replace("shared lib", "copy"))
    run("check", *opts, main, error="conflicting manifests")
    manifest("right", "right", "module right\nmodule left\n" + dep)
    run("check", *opts, main, error="ambiguous module")
    manifest("right", "right", "module right\n" + dep)
    for extra, error in [(dep + dep, "duplicate dependency"), ("dependency x bad x", "expected dependency"),
                         ("dependency x 1.0.0", "relative dependency"), ("dependency x 1.0.0 /x", "relative dependency")]:
        manifest("app", "demo", edges + extra)
        run("check", *opts, main, error=error)
    # A nested dependency cannot be reached by spelling its private file as a local import.
    manifest("app/vendor", "vendor", "module library\n")
    write(app.parent / "vendor" / "hidden.lang", "module vendor.hidden\n")
    manifest("app", "demo", edges + "dependency vendor 1.0.0 vendor/package.nlpkg\n")
    write(main, "import vendor.hidden\n" + body)
    run("check", *opts, main, error="belongs to nested package")

    # A running session must re-read every pin even if no source file changed.
    live = manifest("live", "live", dep)
    script = write(live.parent / "main.lang", """from math.scale import scale
val value = scale(7)
console.write_line(f"{value}")?
""")
    executable = root / "live-app"
    session = subprocess.Popen([cli, "build", "--package", live, "--session", script, executable],
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        def request(number, ok):
            session.stdin.write(("" if number == 1 else "\n") + ":resources\n")
            session.stdin.flush()
            for line in session.stdout:
                if line.startswith("{"):
                    report = json.loads(line)
                    assert report["requests"] == number and report["ok"] == ok, report
                    return report
            raise AssertionError("session ended before the resource report")

        request(1, True)
        assert subprocess.check_output([executable], text=True, timeout=10) == "21\n"
        manifest("live", "live", dep.replace("2.0.0+local", "2.0.1"))
        request(2, False)
        assert subprocess.check_output([executable], text=True, timeout=10) == "21\n"
        manifest("live", "live", dep)
        assert request(3, True)["published_bytes"] == 0
        write(helper, helper.read_text().replace("return 3", "return 4"))
        request(4, True)
        assert subprocess.check_output([executable], text=True, timeout=10) == "28\n"
        _, errors = session.communicate(":quit\n", timeout=10)
        assert session.returncode == 1 and "requires shared 2.0.1" in errors, errors
    finally:
        if session.poll() is None:
            session.kill()
            session.wait()

    # Release comparison must follow each version's own dependency graph.
    manifests = []
    for version, number in [("1.0.0", "1"), ("1.0.1", "2")]:
        manifest("lib" + number, "library", "module data\n", number + ".0.0")
        value = '"error"' if number == "1" else "false"
        write(root / ("lib" + number) / "data.lang", f"""module data
public function read() -> Result[Int]:
    return Err({value})
""")
        pkg = manifest(version, "demo", f"module service\ndependency library {number}.0.0 ../lib{number}/package.nlpkg\n", version)
        write(pkg.parent / "service.lang", """module service
from data import read
public function fetch() -> Result[Int]:
    return read()
""")
        manifests.append(pkg)
    result = subprocess.run([cli, "check-release", *manifests], text=True, capture_output=True, timeout=10)
    assert result.returncode == 3 and "minimum major" in result.stdout and "BREAK service::fetch" in result.stdout, result
