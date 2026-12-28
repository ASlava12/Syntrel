"""Measure Edge parsing with a fixed If-Match and variable If-None-Match lists."""
import argparse
import csv
from pathlib import Path
import subprocess
import sys
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("before", type=Path)
parser.add_argument("after", type=Path)
parser.add_argument("--rounds", default=8, type=int)
args = parser.parse_args()
if args.rounds < 1:
    parser.error("rounds must be positive")

builds = [("before", args.before.resolve()), ("after", args.after.resolve())]
cases = [(width, mode, n) for width, maximum in (("short", 512), ("wide", 128))
         for n in (1, 8, 64, maximum) for mode in ("single", "repeat") if n > 1 or mode == "single"]
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(("round", "width", "layout", "items", "requests", "build", "ns_per_request"))
for _, binary in builds:
    subprocess.run([binary, "8", "1000", "repeat", "short"], check=True, timeout=30)
for trial in range(1, args.rounds + 1):
    for width, mode, n in cases:
        requests = min(80000, 196608 // n)
        for build, binary in builds:
            start = time.perf_counter_ns()
            subprocess.run([binary, str(n), str(requests), mode, width], check=True, timeout=60)
            elapsed = time.perf_counter_ns() - start
            out.writerow((trial, width, mode, n, requests, build, round(elapsed / requests, 2)))
            sys.stdout.flush()
    builds.reverse()
    cases.reverse()
