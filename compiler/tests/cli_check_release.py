"""Release policy combines the source and component contracts of all public modules."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
example = Path(__file__).resolve().parents[2] / "examples" / "api"


def check(old, new, status, *messages, args=()):
    result = subprocess.run([cli, "check-release", old, new, *args], capture_output=True, text=True, timeout=10)
    assert result.returncode == status, result
    assert all(message in result.stdout + result.stderr for message in messages), result
    assert ("OK: version covers" in result.stdout) == (status == 0), result
    return result


old_example, new_example = (example / version / "package.nlpkg" for version in ("v1", "v2"))
check(old_example, new_example, 4, "REVIEW batch::first", "minimum major", "REVIEW unresolved")
check(old_example, new_example, 0, "CLIENT checked 2", "BREAK batch::first::[Int]", "ADD sensor::maximum",
      "BREAK component sensor::read_count", "minimum major", args=("--client", "batch", example / "client.lsyn"))
check(old_example, new_example, 0, "CLIENT checked 2", "BREAK candidate rejected the baseline client",
      "Result[Bool, Text | UInt[64]]", "minimum major",
      args=("--client", "batch", example / "client.lsyn", "--client", "batch", example / "status_client.lsyn"))
check(old_example, new_example, 1, "E_PACKAGE", args=("--client", "typo", example / "client.lsyn"))
check(old_example, new_example, 1, "E_IMPORT", args=("--client", "sensor", example / "client.lsyn"))
check(old_example, new_example, 2, "check-release", args=("--client", "batch"))

with tempfile.TemporaryDirectory() as work:
    old, new = (Path(work) / side / "package.nlpkg" for side in ("old", "new"))
    base = """module meter
public function read(n: Int) -> Int:
    return n
"""
    changed = base.replace("read(n:", "read(value:").replace("return n", "return value")
    extra = "public function default_value() -> Int:\n    return 0\n"
    for manifest in (old, new):
        manifest.parent.mkdir()
        (manifest.parent / "meter.lsyn").write_text(base)

    def write(path, version, additional=""):
        path.write_text(f"# local library\npackage test.tools\nversion {version}\nmodule meter\n{additional}")

    def source(body):
        (new.parent / "meter.lsyn").write_text(body)

    write(old, "1.9.9+linux")
    for version in ["1.9.10", "1.10.0", "2.0.0", "1234567890123456789012345.0.0+build.9"]:
        write(new, version)
        check(old, new, 0, "minimum patch")
    for version in ["1.9.9+macos", "1.9.8", "1.8.20", "0.91.91"]:
        write(new, version)
        check(old, new, 3, "version must increase")
    for version in ["1.2", "1.2.3.4", "1.02.3", "1.2.3+", "1.2.3+test..1", "1.2.3-beta.01", "-1.0.0"]:
        write(new, version)
        check(old, new, 1, "E_PACKAGE", "version MAJOR.MINOR.PATCH")

    # Internal storage changes alone do not mandate a major version bump.
    baseline = old.parent / "meter.lsyn"
    counter = "public struct Counter:\n    step: Int = 1\n"
    cache = "    module cache: Int = 0\n"
    baseline.write_text(base + counter + cache)
    write(new, "1.9.10")
    source(base + counter + cache.replace("cache", "memo"))
    check(old, new, 4, "REVIEW meter::Counter", "minimum patch", "REVIEW unresolved")
    source(base + counter.replace("    step:", cache + "    step:"))
    check(old, new, 3, "BREAK meter::Counter", "minimum major")
    source(base + counter + cache + "    extra: Int = 0\n")
    check(old, new, 3, "ADD meter::Counter  field extra", "minimum minor")
    write(new, "1.10.0")
    check(old, new, 4, "minimum minor", "REVIEW unresolved")
    baseline.write_text(base + counter)
    source(base + counter + cache)
    check(old, new, 3, "invalidate closed patterns", "minimum major")
    baseline.write_text(base)

    source(base + extra)
    write(new, "1.9.10")
    check(old, new, 3, "ADD meter::default_value", "minimum minor")
    write(new, "1.10.0")
    check(old, new, 0, "minimum minor")
    source(changed)
    check(old, new, 3, "changed parameter names", "minimum major")
    write(new, "2.0.0")
    check(old, new, 0, "minimum major")
    source(base.replace("    return n", "    requires n >= 0\n    return n"))
    check(old, new, 4, "REVIEW meter::read", "requires or ensures")
    source(changed)
    write(old, "0.9.9")
    write(new, "0.9.10")
    check(old, new, 3, "minimum minor")
    write(new, "0.10.0")
    check(old, new, 0, "minimum minor")

    # Source-compatible narrowing changes the exact component ABI.
    source(base)
    (old.parent / "meter.lsyn").write_text(base.replace("return n", "return Shared(n).get()"))
    write(old, "1.0.0")
    write(new, "1.0.1")
    check(old, new, 0, "NARROW meter::read")
    write(new, "1.0.1", "component meter.read\n")
    check(old, new, 3, "ADD component", "minimum minor")
    write(old, "1.0.0", "component meter.read\n")
    check(old, new, 3, "NARROW", "BREAK component meter::read", "minimum major")
    write(new, "1.1.0")
    check(old, new, 3, "BREAK removed component", "minimum major")
    (old.parent / "meter.lsyn").write_text(base)
    write(old, "1.0.0")
    for directive in ["version 1.0.1", "module meter", "module ../outside", "module std.files",
                      "component unknown.read", "component meter.missing", "component meter.read\ncomponent meter.read",
                      "components meter.read", "module meter unexpected", "package again"]:
        write(new, "2.0.0", directive)
        check(old, new, 1, "E_PACKAGE")
    new.write_text("package different\nversion 2.0.0\nmodule meter\n")
    check(old, new, 1, "package name changed")
    new.write_text("#" * 65537)
    check(old, new, 1, "expected package and version")
    write(new, "1.0.1", "#" * 65537 + "\n")
    check(old, new, 0)
    with new.open("a") as stream:
        stream.write("module meter\n")
    check(old, new, 1, "duplicate module")

    # A nested module imports relative to the manifest. New modules are compiled, too.
    nested = new.parent / "io" / "sample.lsyn"
    nested.parent.mkdir()
    write(new, "1.0.1", "module io.sample\n")
    check(old, new, 1, "E_IMPORT")
    nested.write_text("module io.other\n" + extra)
    check(old, new, 1, "E_PACKAGE", "expected module")
    nested.write_text("module io.sample\n" + extra.replace("return 0", "return false"))
    check(old, new, 1, "error[")
    nested.write_text("module io.sample\nfrom meter import read\n" + extra.replace("return 0", "return read(0)"))
    check(old, new, 3, "ADD module io.sample", "minimum minor")
    write(new, "1.1.0", "module io.sample\n")
    check(old, new, 0, "ADD module io.sample")
    write(old, "1.2.0")
    check(new, old, 3, "BREAK removed module io.sample", "minimum major")


    # A manifest uses the same root containment check as normal imports.
    if sys.platform != "win32":
        nested.unlink()
        external = Path(work) / "external.lsyn"
        external.write_text("module io.sample\n" + extra)
        nested.symlink_to(external)
        check(old, new, 1, "E_IMPORT", "outside the root source directory")
