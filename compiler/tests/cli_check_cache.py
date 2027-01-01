"""Fresh processes must never hide a changed test or a broken proof."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
edge = Path(__file__).resolve().parents[2] / "examples/edge"
helper = """module helpers
public function leaf(n: UInt[8]) -> UInt[8]:
    requires n < 254
    return n + 1
"""
suite = """from helpers import leaf

function root(n: UInt[8]) -> UInt[8]:
    requires n < 254
    ensures result == n + 1
    return leaf(n)

@test
function chain():
    assert root(1) == 2

@test
function other():
    assert true
"""

with tempfile.TemporaryDirectory() as work:
    project = Path(work)
    cache = project / "user-cache"
    env = dict(os.environ, XDG_CACHE_HOME=str(cache))
    dep = project / "helpers.lsyn"
    src = project / "suite_test.lsyn"
    dep.write_text(helper)
    src.write_text(suite)
    proof = ["--prove", src.name, "root"]

    def run(*options, status=0, cached=True, cwd=project, targets=proof):
        cmd = [cli, "test"] + (["--cached"] if cached else []) + list(options) + targets
        r = subprocess.run(cmd, cwd=cwd, env=env, text=True, capture_output=True, timeout=30)
        assert r.returncode == status, r
        return r

    assert "2 passed" in run(cached=False).stdout and not cache.exists()
    cold = run()
    assert "2 passed" in cold.stdout and "0 proofs reused, 1 checked" in cold.stdout, cold
    if os.name != "posix":
        assert "unavailable" in cold.stderr and "2 passed" in run().stdout
        sys.exit(0)
    warm = run()
    assert "2 reused" in warm.stdout and "1 proof reused, 0 checked" in warm.stdout, warm
    assert "2 passed" in run(cached=False).stdout
    store, = (cache / "syntrel-checks-v1").glob("*.checks")
    data = store.read_bytes()
    assert len(data) == 4 * 32 and not store.stat().st_mode & 0o077
    assert not store.parent.stat().st_mode & 0o077
    # Damage a single record, then truncate. Both must force a cold check.
    for bad in [data[:-1] + bytes([data[-1] ^ 1]), data[:32], b""]:
        store.write_bytes(bad)
        assert "2 passed" in run().stdout and store.read_bytes() == data

    dep.write_text(helper.replace("n + 1", "n + 2"))
    for _ in range(2):
        bad = run(status=1)
        assert "REUSED ./suite_test.lsyn other" in bad.stdout, bad
        assert "FAIL ./suite_test.lsyn chain" in bad.stderr and "E_COUNTEREXAMPLE" in bad.stderr, bad
        assert bad.stderr == run(status=1, cached=False).stderr
    dep.write_text(helper)
    recovered = run()
    assert "1 passed" in recovered.stdout and "0 proofs reused, 1 checked" in recovered.stdout, recovered
    src.write_text(suite.replace("result == n + 1", "result <= 2"))
    missed = run(status=1)
    assert "1 passed" in missed.stdout and "E_COUNTEREXAMPLE" in missed.stderr, missed
    src.write_text(suite)
    run()
    for opts in [("--jit",), ("--both",), ("--steps", "1000"), ("--steps", "2000")]:
        assert "2 passed" in run(*opts).stdout
        assert "2 reused" in run(*opts).stdout
    assert "E_LIMIT" in run("--steps", "1", status=1).stderr
    for opts in [("--aot",), ("--session",), ("--cached",)]:
        assert "E_ARGUMENT" in run(*opts, status=1).stderr

    # Track named callbacks and closures even through a list and a return value.
    src.write_text(suite + """
function apply(f: (UInt[8]) -> UInt[8] effects [], n: UInt[8]) -> UInt[8]:
    return f(n)

function extra(x: UInt[8]) -> UInt[8]:
    return x + 1

function select(n: UInt[8]) -> (UInt[8]) -> UInt[8] effects []:
    val f: (UInt[8]) -> UInt[8] effects [] = x => extra(x) + n
    val items = [f, f]
    return items[0]

@test
function indirect():
    assert apply(root, 1) == 2
    assert apply(select(2), 1) == 4
""")
    run()
    assert "0 passed, 0 failed, 0 invalid files, 3 reused" in run().stdout
    callbacks = src.read_text()
    for before, after in [("return x + 1", "return x + 2"), ("extra(x) + n", "extra(x) - n")]:
        src.write_text(callbacks.replace(before, after))
        failed = run(status=1)
        assert "FAIL ./suite_test.lsyn indirect" in failed.stderr, failed
        assert "2 reused" in failed.stdout and "1 proof reused" in failed.stdout, failed
        assert failed.stderr == run(status=1, cached=False).stderr
        src.write_text(callbacks)
        assert "1 passed, 0 failed, 0 invalid files, 2 reused" in run().stdout

    store.parent.chmod(0o755)
    unavailable = run()
    assert "unavailable" in unavailable.stderr and "3 passed" in unavailable.stdout, unavailable
    store.parent.chmod(0o700)
    original = store.with_suffix(".original")
    store.rename(original)
    store.symlink_to(original)
    assert "3 passed" in run().stdout and original.read_bytes() == store.read_bytes()

    # Real binary header, generated call descriptions and HTTP/2 contracts.
    for directory in ["http/http2", "tests", "src"]:
        shutil.copytree(edge / directory, project / directory)
    goals = ["--prove", "http/http2/check.lsyn", "checked_frame",
             "--prove", "http/http2/frame.lsyn", "Header"]
    first = run(targets=goals)
    second = run(targets=goals)
    assert "42 passed" in first.stdout and "30 proofs reused, 0 checked" in second.stdout, second
    assert "1 proof reused, 0 checked" in second.stdout and "42 reused" in second.stdout, second
    check = project / "http/http2/check.lsyn"
    check.write_text(check.read_text().replace(" + 9", " + 8", 1))
    failed = run(targets=goals, status=1)
    assert "E_COUNTEREXAMPLE" in failed.stderr and "30 proofs reused, 0 checked" in failed.stdout, failed
