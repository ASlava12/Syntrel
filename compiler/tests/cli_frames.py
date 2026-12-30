"""Page allocation, stale handles, and the freestanding object boundary."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixture = Path(__file__).parent / "fixtures/frames.lsyn"


def placements(mask, requests):
    # Independent reference, no gap ordering or grouping.
    taken = {mask}
    for size in requests:
        if size:
            runs = [((1 << size) - 1) << start for start in range(9 - size)]
            taken = {old | run for old in taken for run in runs if not old & run}
    return bool(taken)


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "client.lsyn"
    cases = [fixture.read_text()]
    requests = [(1, 1, 1, 1, 0), (1, 2, 0, 2, 0), (1, 1, 2, 2, 0), (1, 1, 1, 2, 1)]
    for index, sizes in enumerate(requests):
        cases.extend(["", "@test", f"function layout_{index}():"])
        for mask in range(256):
            expected = str(placements(mask, sizes)).lower()
            args = ", ".join(map(str, (mask, *sizes[:4], expected, sizes[4])))
            cases.append(f"    assert check_runs({args}) == Some(true)")
    src.write_text("\n".join(cases) + "\n")
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([cli, "test", mode, src], timeout=55)
        assert b"9 passed, 0 failed" in output, output[-200:]

    for text, code in [
        ("function fake() -> frames.Run:\n    return frames.Run(0, 0, 0, 1)", "E_VISIBILITY"),
        ("function duplicate() -> Option[Bool]:\n    var a = frames.pool(0, 4096)?\n"
         "    var b = a\n    return Some(a.allocate() == b.allocate())", "E_COPY"),
    ]:
        src.write_text("from std import frames\n" + text + "\n")
        p = subprocess.run([cli, "check", src], capture_output=True, timeout=10)
        assert p.returncode and code.encode() in p.stderr, p
    if b"riscv64-none\t" in subprocess.check_output([cli, "targets"]):
        for name in ("edges", "fragmented", "foreign", "high", "splits", "placement", "gaps", "pairs", "check_runs", "five_holes"):
            report = subprocess.check_output([cli, "emit-object", fixture, name, Path(work) / "frames.o",
                                              "riscv64-none", "--stack-guard", "--report"], timeout=15)
            assert b"runtime" not in report and b"undefined" not in report, report
