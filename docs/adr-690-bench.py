"""Measure slice and range builds of adr-690-compare.lsyn."""
from pathlib import Path
from statistics import median
import subprocess
import sys
import time

programs = [Path(arg).resolve() for arg in sys.argv[1:]]
if len(programs) != 2:
    raise SystemExit("usage: adr-690-bench.py SLICE RANGE")
for field, matched in [("!Connection: close", True), ("!Connectiox: close", False)]:
    times = {program: [] for program in programs}
    for trial in range(7):
        count = 5_000_000 if trial else 1000
        for program in programs:
            start = time.perf_counter_ns()
            result = subprocess.check_output([program, field, str(count)], text=True, timeout=30)
            duration = time.perf_counter_ns() - start
            if result != f"{count if matched else 0}\n":
                raise ValueError((program, field, result))
            if trial:
                times[program].append(duration / count)
        programs.reverse()
    for program, samples in times.items():
        print(field, program.name, round(median(samples), 2), "ns")
