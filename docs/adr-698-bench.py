"""Measure runtime operands in two builds of adr-698-arithmetic.lsyn."""
from pathlib import Path
from statistics import median
import operator
import subprocess
import sys
import time

programs = [Path(arg).resolve() for arg in sys.argv[1:]]
if len(programs) != 2 or programs[0] == programs[1]:
    raise SystemExit("usage: adr-698-bench.py BEFORE AFTER")
operations = {"add": operator.add, "mul": operator.mul, "div": operator.floordiv, "mod": operator.mod}
for x, y in [(-123456789, 97), (2**64 - 1, -(2**32 + 3)),
             (2**130 + 13, 2**64 - 1), (2**130 + 13, 2**65 + 1)]:
    for op, evaluate in operations.items():
        if abs(x) > 2**64 and op in ("add", "mul"):
            continue
        samples = {program: [] for program in programs}
        expected = f"{evaluate(x, y)}\n"
        order = programs.copy()
        for trial in range(7):
            count = (300_000 if abs(x) > 2**64 else 1_000_000) if trial else 1000
            for program in order:
                start = time.perf_counter_ns()
                result = subprocess.check_output([program, op, str(x), str(y), str(count)], text=True, timeout=30)
                elapsed = time.perf_counter_ns() - start
                if result != expected:
                    raise ValueError((program, op, x, y, result, expected))
                if trial:
                    samples[program].append(elapsed / count)
            order.reverse()
        print(x, y, op, *(round(median(v), 2) for v in samples.values()), flush=True)
