"""Cross-check std.scheduler with a sorted list of runnable slots."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile

rng = random.Random(1072)
program = ["from std import scheduler"]
for current in range(64):
    program.extend(["", "@test", f"function slot_{current}():"])
    for mask in [0, 1 << current, 1 << ((current + 63) % 64), (1 << 64) - 1,
                 0x8000000000000001, rng.getrandbits(64)]:
        ready = [n for n in range(64) if mask & (1 << n)]
        after = [n for n in ready if n > current]
        expected = f"Some({(after or ready)[0]})" if ready else "None"
        program.append(f"    assert scheduler.round_robin({mask}, {current}) == {expected}")

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "policy.lsyn"
    src.write_text("\n".join(program) + "\n")
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([sys.argv[1], "test", mode, src], timeout=40)
        assert b"64 passed, 0 failed" in output, output[-200:]

# Compare the two-slot loader policy with an independent ready-set model.
loader = Path(__file__).resolve().parents[2] / "examples/kernel/riscv64/loader.lsyn"
cases = [loader.read_text(), "@test", "function retirement_policy():"]
maximum = (1 << 64) - 1
for slot in (0, 1, 2, maximum):
    for mask in range(5):
        for cursor, end in ((0, 0), (0, 2), (1, 2), (3, 2), (maximum - 1, maximum), (maximum, maximum)):
            ready = {i for i in range(2) if mask & (1 << i)}
            if slot not in ready or mask > 3 or cursor > end:
                expected = (4, 0)
            else:
                ready.remove(slot)
                expected = (sum(1 << i for i in ready), cursor + 1 if cursor < end else 0)
            cases.append(f"    assert retire({slot}, {mask}, {cursor}, {end}) == {expected}")
with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "retirement.lsyn"
    src.write_text("\n".join(cases) + "\n")
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([sys.argv[1], "test", mode, src], timeout=30)
        assert b"1 passed, 0 failed" in output, output[-200:]
