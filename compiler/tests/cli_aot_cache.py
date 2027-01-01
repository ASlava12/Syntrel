"""Fresh AOT runs reuse complete linked suites only after checking their inputs."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    cache = root / "cache"
    env = dict(os.environ, XDG_CACHE_HOME=str(cache))
    a = root / "a_test.lsyn"
    b = root / "b_test.lsyn"
    dep = root / "helpers.lsyn"
    dep.write_text("module helpers\npublic function value() -> Int:\n    return 3\n")
    a.write_text("""from helpers import value

@test
function number():
    assert value() == 3

@test
function sibling():
    assert true
""")
    b.write_text("""function step(x: UInt[8]) -> UInt[8]:
    requires x <= 253
    ensures result == x + 1
    return x + 1

@test
function independent():
    assert step(0) == 1
""")

    def run(*options, cached=True, status=0):
        args = [cli, "test", "--aot"] + ["--cached"] * cached + list(options)
        result = subprocess.run([*args, "--prove", b.name, "step"], cwd=root, env=env,
                                text=True, capture_output=True, timeout=30)
        assert result.returncode == status, result
        return result

    assert "3 passed" in run(cached=False).stdout and not cache.exists()
    assert "3 passed" in run().stdout
    warm = run()
    assert "3 reused" in warm.stdout and "1 proof reused" in warm.stdout, warm
    snapshot, = (cache / "syntrel-checks-v1").glob("*.aot")
    assert snapshot.stat().st_mode & 0o077 == 0
    data = snapshot.read_bytes()
    assert b"function step" not in data and b"LANG_PROCESS" not in data
    # Invalid receipt length even with a valid outer checksum.
    body = b"\xff" * 4 + data[36:]
    for damaged in [data[:-1], hashlib.sha256(len(body).to_bytes(8, sys.byteorder) + body).digest() + body]:
        snapshot.write_bytes(damaged)
        assert "3 passed" in run().stdout
        assert "3 reused" in run().stdout

    # A shared native image means the sibling must run again too.
    dep.write_text(dep.read_text().replace("return 3", "return 4"))
    for _ in range(2):
        bad = run(status=1)
        assert "1 passed, 1 failed, 0 invalid files, 1 reused" in bad.stdout, bad
        assert "PASS ./a_test.lsyn sibling" in bad.stdout and "REUSED ./b_test.lsyn independent" in bad.stdout, bad
        assert "FAIL ./a_test.lsyn number" in bad.stderr and bad.stderr == run(cached=False, status=1).stderr
    dep.write_text(dep.read_text().replace("return 4", "return 3"))
    assert "2 passed, 0 failed, 0 invalid files, 1 reused" in run().stdout
    env["SYNTREL_CACHE_TEST_CONTEXT"] = "changed"
    assert "3 passed" in run().stdout
    assert "3 reused" in run().stdout
    assert "3 passed" in run("--steps", "1000").stdout
    assert "3 reused" in run("--steps", "1000").stdout
    assert "E_LIMIT" in run("--steps", "1", status=1).stderr
    for _ in range(2):
        assert "3 passed" in run("--wall-ms", "5000").stdout
