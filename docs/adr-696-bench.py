"""Compare two AOT builds of adr-696-add.lsyn."""
from pathlib import Path
from statistics import median
import subprocess
import sys
import time

programs = [Path(arg).resolve() for arg in sys.argv[1:]]
if len(programs) != 2:
    raise SystemExit("usage: adr-696-bench.py BEFORE AFTER")
for initial in (0, -1_000_000, 2**128 - 1):
    times = {program: [] for program in programs}
    for trial in range(7):
        count = 2_000_000 if trial else 1000
        for program in programs:
            start = time.perf_counter_ns()
            result = subprocess.check_output([program, str(initial), str(count)], text=True, timeout=30)
            duration = time.perf_counter_ns() - start
            if result != f"{initial + count}\n":
                raise ValueError((program, str(initial), result))
            if trial:
                times[program].append(duration / count)
        programs.reverse()
    for program, samples in times.items():
        print(initial, program.name, round(median(samples), 2), "ns")
