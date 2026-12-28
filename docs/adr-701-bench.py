"""Measure paired division and remainder with two builds of adr-701-divmod.lsyn."""
from pathlib import Path
from statistics import median
import subprocess
import sys
import time

programs = [Path(arg).resolve() for arg in sys.argv[1:]]
if len(programs) != 2 or programs[0] == programs[1]:
    raise SystemExit("usage: adr-701-bench.py BEFORE AFTER")
for x, y, rounds in [(-123456789, 97, 1_000_000),
                     (2**130 + 13, 2**64 - 1, 1_000_000),
                     (2**130 + 13, 2**65 + 1, 300_000),
                     (-(2**512 + 17), 2**255 + 5, 40_000)]:
    for op in ("qr", "rq"):
        expected = divmod(x, y)
        samples = {program: [] for program in programs}
        order = programs.copy()
        for trial in range(7):
            count = rounds if trial else 1000
            for program in order:
                start = time.perf_counter_ns()
                result = subprocess.check_output([program, op, str(x), str(y), str(count)], timeout=30)
                elapsed = time.perf_counter_ns() - start
                if tuple(map(int, result.split())) != expected:
                    raise ValueError((program, op, x, y, result, expected))
                if trial:
                    samples[program].append(elapsed / count)
            order.reverse()
        before, after = samples.values()
        print(abs(x).bit_length(), abs(y).bit_length(), op, round(median(before), 2),
              round(median(after), 2), sum(b < a for a, b in zip(before, after)), flush=True)
