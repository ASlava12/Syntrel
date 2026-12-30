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

# Exhaustively check short uneven ranges and boundaries near UInt[64].max.
maximum = (1 << 64) - 1
program.extend(["", "@test", "function ranges():",
                "    assert scheduler.split_range(42, 0, 0) == None",
                "    assert scheduler.split_range(42, 2, 2) == None"])
for workers in range(1, 9):
    for count in (0, 1, workers - 1, workers, workers + 1, 29, maximum):
        low = 0
        for worker in range(workers):
            # Repeated ceiling division of the remaining work, with Python integers.
            left = workers - worker
            high = low + (count - low + left - 1) // left
            program.append(f"    assert scheduler.split_range({count}, {workers}, {worker}) == Some(({low}, {high}))")
            low = high
        assert low == count
program.append(f"    assert scheduler.split_range({maximum}, {maximum}, {maximum-1}) == Some(({maximum-1}, {maximum}))")

# Compare preferred-first selection against an ordered list of vacancies.
program.extend(["", "@test", "function invalid_pool():"])
for args in [(0, 0, 0), (0, 65, 0), (0, maximum, 1), (0, 64, 64), (8, 3, 0), (1 << 63, 63, 0)]:
    program.append(f"    assert scheduler.free_slot{args} == None")
for width in (1, 2, 3, 8, 32, 63, 64):
    program.extend(["", "@test", f"function pool_{width}():"])
    full = (1 << width) - 1
    for start in sorted({0, width // 2, width - 1}):
        for busy in [0, full, full ^ 1, full >> 1, 1 << start, full ^ (1 << start)]:
            free = [i for i in range(width) if not busy & (1 << i)]
            ordered = sorted(free, key=lambda i: (i - start) % width)
            expected = f"Some({ordered[0]})" if free else "None"
            program.append(f"    assert scheduler.free_slot({busy}, {width}, {start}) == {expected}")

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "policy.lsyn"
    src.write_text("\n".join(program) + "\n")
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([sys.argv[1], "test", mode, src], timeout=40)
        assert b"73 passed, 0 failed" in output, output[-200:]

# Compare the configurable loader policy with an independent ready-set model.
loader = Path(__file__).resolve().parents[2] / "examples/kernel/riscv64/loader.lsyn"
cases = [loader.read_text()]


def model(slot, mask, last, total, event, slots):
    invalid = (256, 0, 0, 0)
    if not 2 <= slots <= 8 or slot >= slots or mask >= 2**slots or total < 2 or last > total:
        return invalid
    running = {i for i in range(slots) if mask & (1 << i)}
    if last == 0 and (slot, mask, event) != (0, 0, 0):
        return invalid
    if last == 1 and (slot, mask, event) not in ((0, 1, 1), (0, 0, 0), (1, 1, 0), (1, 1, 15)):
        return invalid
    pending = range(last + 1, total + 1)
    if event == 1:
        if slot not in running:
            return invalid
        running.remove(slot)
    else:
        if slot in running or not pending:
            return invalid
        if event == 15:
            return (mask, last, 0, 0) if running else invalid
        if event not in (0, 13, 14):
            return invalid
        if event == 0:
            running.add(slot)
        last, pending = pending[0], pending[1:]
    ready = sum(1 << i for i in running)
    order = list(range(slot, slots)) + list(range(slot))
    free = [i for i in order if i not in running]
    if free and pending:
        return (ready, last, free[0], pending[0])
    return (ready, last, 0, 0)


groups = 0
for slot in (0, 1, 2, maximum):
    for mask in range(5):
        cases.extend(["", "@test", f"function dispatch_{groups}():"])
        groups += 1
        bounds = [(0, 2), (1, 1), (1, 2), (1, 5), (2, 2), (2, 3), (3, 2),
                  (maximum - 2, maximum), (maximum - 1, maximum), (maximum, maximum)]
        for cursor, end in bounds:
            for event in (0, 1, 13, 14, 15, maximum):
                args = (slot, mask, cursor, end, event, 2)
                cases.append(f"    assert dispatch{args} == {model(*args)}")
for slots in range(1, 10):
    cases.extend(["", "@test", f"function dispatch_{groups}():"])
    groups += 1
    for _ in range(32):
        slot = rng.randrange(slots)
        mask = rng.randrange(1 << slots)
        event = 1 if mask & (1 << slot) else rng.choice([0, 0, 13, 14, 15])
        args = (slot, mask, 10, 20, event, slots)
        cases.append(f"    assert dispatch{args} == {model(*args)}")
with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "dispatch.lsyn"
    src.write_text("\n".join(cases) + "\n")
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([sys.argv[1], "test", mode, src], timeout=30)
        assert f"{groups} passed, 0 failed".encode() in output, output[-200:]
