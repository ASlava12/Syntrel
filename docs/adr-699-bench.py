"""Measure literal operands in two builds of adr-699-literal.lsyn."""
from pathlib import Path
from statistics import median
import operator
import subprocess
import sys
import time

programs = [Path(arg).resolve() for arg in sys.argv[1:]]
if len(programs) != 2 or programs[0] == programs[1]:
    raise SystemExit("usage: adr-699-bench.py BEFORE AFTER")
operations = {"add": operator.add, "mul": operator.mul, "div": operator.floordiv, "mod": operator.mod}
for x in (-123456789, 2**130 + 13):
    for op, evaluate in operations.items():
        y = 1000 if op == "div" else 10
        samples = {program: [] for program in programs}
        expected = f"{evaluate(x, y)}\n"
        order = programs.copy()
        for trial in range(7):
            count = 1_000_000 if trial else 1000
            for program in order:
                start = time.perf_counter_ns()
                result = subprocess.check_output([program, op, str(x), str(count)], text=True, timeout=30)
                elapsed = time.perf_counter_ns() - start
                if result != expected:
                    raise ValueError((program, op, x, y, result, expected))
                if trial:
                    samples[program].append(elapsed / count)
            order.reverse()
        print(x, y, op, *(round(median(v), 2) for v in samples.values()), flush=True)
