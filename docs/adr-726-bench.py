"""Interleave two builds of adr-726-ascii.lsyn, checking every result."""
from pathlib import Path
import csv
import subprocess
import sys
import time

apps = [("before", Path(sys.argv[1]).resolve()), ("after", Path(sys.argv[2]).resolve())]
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(["length", "case", "pair", "build", "ns_per_call"])
cases = [(4, "match"), (16, "match"), (17, "match"), (32, "match"),
         (64, "match"), (256, "match"), (64, "first"), (64, "last")]
if sys.argv[3:] == ["--short"]:
    cases = [(n, "match") for n in [*range(1, 18), 32, 64, 256]]
    cases += [(n, mode) for n in (4, 7, 8, 15, 64) for mode in ("first", "last")]
for n, mode in cases:
    pattern = ("Content-Encoding" * 16)[:n]
    value = pattern.swapcase()
    if mode == "first":
        value = "!" + value[1:]
    elif mode == "last":
        value = value[:-1] + "!"
    rounds = 2_000_000 if n < 128 else 500_000
    for i in range(9):
        for label, app in (reversed(apps) if i % 2 else apps):
            start = time.perf_counter_ns()
            hits = subprocess.check_output([app, "_" + value, pattern, str(rounds)], timeout=15)
            elapsed = time.perf_counter_ns() - start
            assert int(hits) == (rounds if mode == "match" else 0)
            if i:
                out.writerow([n, mode, i, label, elapsed / rounds])
