"""Model bounded FIFO operations, including wraparound, on all execution paths."""
from collections import deque
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = sys.argv[1]
cases = ["""from std import ring

function probe() -> UInt[64]:
    var q = ring.queue(array.fill(0 as UInt[64], 3))
    if not q.push(1) or not q.push(2) or not q.push(3) or q.push(4):
        return 0
    if q.pop() != Some(1) or not q.push(4):
        return 0
    if q.pop() != Some(2) or q.pop() != Some(3) or q.pop() != Some(4):
        return 0
    return q.capacity()

@test
function items():
    assert probe() == 3
    var names = ring.queue(array.fill("", 1))
    assert names.front() == None
    assert names.push("one")
    assert not names.push("two")
    assert names.pop() == Some("one")
    assert names.push("two")
    assert names.pop() == Some("two")
    assert names.pop() == None
"""]
capacities = (0, 1, 2, 3, 7)
for n in capacities:
    rng = random.Random(n)
    model = deque()
    cases.extend(["", "@test", f"function fifo_{n}():",
                  f"    var q = ring.queue(array.fill(255 as UInt[8], {n}))",
                  f"    assert q.capacity() == {n}"])
    for value in range(48):
        if rng.randrange(2):
            ok = len(model) < n
            cases.append(f"    assert q.push({value}) == {str(ok).lower()}")
            if ok:
                model.append(value)
        else:
            expected = f"Some({model.popleft()})" if model else "None"
            cases.append(f"    assert q.pop() == {expected}")
        first = f"Some({model[0]})" if model else "None"
        cases.append(f"    assert q.front() == {first} and q.length() == {len(model)}")
        cases.append(f"    assert q.full() == {str(len(model) == n).lower()}")

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "fifo.lsyn"
    src.write_text("\n".join(cases) + "\n")
    for mode in ("--both", "--aot"):
        result = subprocess.check_output([cli, "test", mode, src], timeout=50)
        assert f"{len(capacities)+1} passed, 0 failed".encode() in result, result[-200:]
    if b"riscv64-none\t" in subprocess.check_output([cli, "targets"]):
        report = subprocess.check_output([cli, "emit-object", src, "probe", Path(work) / "fifo.o",
                                          "riscv64-none", "--stack-guard", "--report"])
        assert b"runtime" not in report and b"undefined" not in report, report
    src.write_text("""from std import ring
function invalid() -> UInt[64]:
    var q = ring.queue(array.fill(false, 3))
    return q.head
""")
    invalid = subprocess.run([cli, "check", src], capture_output=True)
    assert invalid.returncode and b"E_VISIBILITY" in invalid.stderr, invalid
