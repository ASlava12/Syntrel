"""Interleave AOT builds of adr-735-tasks.lsyn and check both worker results."""
import csv
from pathlib import Path
import subprocess
import sys


def expected(seed):
    # Once the residue is 0 or 1, each pair of iterations adds seven.
    left = 8_000_000
    while seed % 7 >= 2:
        seed += 5 if seed % 7 == 2 else 2
        left -= 1
    return seed + (left // 2) * 7 + (left % 2) * 5


apps = [("before", Path(sys.argv[1]).resolve()), ("after", Path(sys.argv[2]).resolve())]
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(["round", "build", "seed", "first", "second", "elapsed_ns"])
for i in range(6):
    for name, app in (reversed(apps) if i % 2 else apps):
        rows = subprocess.check_output([app], text=True, timeout=30).splitlines()
        assert len(rows) == 9
        for seed, row in enumerate(rows):
            index, first, second, elapsed = map(int, row.split(","))
            assert (index, first, second) == (seed, expected(seed), expected(seed + 1))
            assert elapsed > 0
            out.writerow([i + 1, name, seed, first, second, elapsed])
