"""Page allocation, stale handles, and the freestanding object boundary."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixture = Path(__file__).parent / "fixtures/frames.lsyn"
for mode in ("--both", "--aot"):
    output = subprocess.check_output([cli, "test", mode, fixture], timeout=30)
    assert b"3 passed, 0 failed" in output, output[-200:]

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "client.lsyn"
    for text, code in [
        ("function fake() -> frames.Run:\n    return frames.Run(0, 0, 0, 1)", "E_VISIBILITY"),
        ("function duplicate() -> Option[Bool]:\n    var a = frames.pool(0, 4096)?\n"
         "    var b = a\n    return Some(a.allocate() == b.allocate())", "E_COPY"),
    ]:
        src.write_text("from std import frames\n" + text + "\n")
        p = subprocess.run([cli, "check", src], capture_output=True, timeout=10)
        assert p.returncode and code.encode() in p.stderr, p
    if b"riscv64-none\t" in subprocess.check_output([cli, "targets"]):
        for name in ("edges", "fragmented", "foreign", "high", "splits", "placement", "gaps", "pairs"):
            report = subprocess.check_output([cli, "emit-object", fixture, name, Path(work) / "frames.o",
                                              "riscv64-none", "--stack-guard", "--report"], timeout=15)
            assert b"runtime" not in report and b"undefined" not in report, report
