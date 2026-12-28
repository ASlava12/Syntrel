"""Measure checked Bytes indexing with alternating AOT builds."""
import csv
from pathlib import Path
import subprocess
import sys
import time

apps = [("before", Path(sys.argv[1]).resolve()), ("after", Path(sys.argv[2]).resolve())]
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(("length", "pair", "build", "ns_per_byte"))
for width in (8, 128, 8192):
    data = ("abcDEF07" * (width // 8))
    rounds = 2**24 // width
    expected = sum(data.encode()) * rounds
    for pair in range(13):
        for name, app in (apps if pair % 2 else reversed(apps)):
            start = time.perf_counter_ns()
            value = subprocess.check_output([app, data, str(rounds)], timeout=15)
            elapsed = time.perf_counter_ns() - start
            if int(value) != expected:
                raise ValueError(f"{name} returned {value!r} instead of {expected}")
            if pair:
                out.writerow((width, pair, name, elapsed / (width * rounds)))
