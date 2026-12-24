"""Normal app runs do not need a size estimate. Explicit quotas still apply."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve().parent / "fixtures/application_limits.lang"


def run(*cmd, error=None, stdin=b"", test_failure=False):
    result = subprocess.run(cmd, input=stdin, capture_output=True, timeout=60)
    if error is not None:
        assert result.returncode == 1 and error in result.stderr, result
        if test_failure:
            assert b"0 passed, 1 failed" in result.stdout, result
        else:
            assert not result.stdout, result
    else:
        assert not result.returncode and not result.stderr, result
    return result.stdout


brief = run(cli, "--help")
full = run(cli, "--help", "all")
assert b"new-lang build" in brief and b"--help all" in brief and b"--steps" not in brief
usage = run(cli, "--help", "build")
assert b"new-lang build " in usage and b"check-release" not in usage
for option in (b"--process-attempts", b"--steps", b"--file-io-bytes", b"--list-work-bytes", b"--output-bytes"):
    assert option in full

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    data = root / "data"
    data.write_bytes(b"x" * 65536)
    missing = root / "missing"
    app = root / "app"
    bundle = root / "bundle"
    run(cli, "build", source, app)
    run(cli, "build-bundle", bundle, f"app={source}")
    for command in ([cli, "start", source], [cli, "start-jit", source], [app], [bundle / "run", "app"]):
        assert not run(*command, data, missing)
    # The same workload must still stop under the former explicit work quota.
    opts = ["--list-work-bytes", str(512 * 1024**2)]
    run(cli, "build", *opts, source, app)
    for command in ([cli, "start", *opts, source], [cli, "start-jit", *opts, source], [app]):
        run(*command, data, error=b"List work budget exhausted")
    # Switching metering on in a live build must not reuse unmetered bodies.
    run(cli, "build", "--session", source, app, stdin=b":steps 1\n:quit\n")
    run(app, data, error=b"execution step budget exhausted")
    # Removing a session limit must recompile metered code as well.
    run(cli, "build", "--session", "--steps", "1", "--list-elements", "1", source, app,
        stdin=b":steps off\n:limits list-elements off\n:quit\n")
    assert not run(app, data)

local = source.with_name("local_limits.lang")
for mode in ("run", "jit"):
    assert run(cli, mode, local, "wide") == b"16777216\n"
    run(cli, mode, "--blob-bytes", "4194304", local, "wide", error=b"value exceeds byte budget")
    run(cli, mode, "--blob-live-bytes", "8388608", local, "wide", error=b"live payload budget exhausted")
    assert run(cli, mode, local, "workload") == b"11249994999\n"
    run(cli, mode, "--steps", "1000000", local, "workload", error=b"execution step budget exhausted")
    run(cli, mode, "--list-elements", "65536", local, "workload", error=b"List exceeds element budget")

for flags in ([], ["--jit"], ["--both"], ["--aot"]):
    assert b"1 passed, 0 failed" in run(cli, "test", *flags, local)
    run(cli, "test", *flags, "--steps", "100", local, test_failure=True, error=b"execution step budget exhausted")

for flags in ([], ["--jit"]):
    script = b""":limits list-elements 2
:limits list-elements off
var items: List[Int] = []
for i in range(0, 70000):
    items.append(i)

items.length()
:quit
"""
    assert run(cli, "repl", *flags, stdin=script) == b"70000\n"
