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
parser.add_argument("--conditions", action="store_true", help="benchmark Conditions.read directly")
args = parser.parse_args()
if args.rounds < 1:
    parser.error("rounds must be positive")

builds = [("before", args.before.resolve()), ("after", args.after.resolve())]
cases = [(width, mode, n) for width, maximum in (("short", 512), ("wide", 128))
         for n in (1, 8, 64, maximum) for mode in ("single", "repeat") if n > 1 or mode == "single"]
if args.conditions:
    cases = [("short", "repeat", n) for n in (1, 8, 64, 128, 256, 512)]


def run(binary, n, requests, mode, width):
    cmd = [binary, str(n), str(requests)]
    if not args.conditions:
        cmd.extend([mode, width])
    subprocess.run(cmd, check=True, timeout=60)


out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(("round", "width", "layout", "items", "requests", "build", "ns_per_request"))
for _, binary in builds:
    run(binary, 8, 1000, "repeat", "short")
for trial in range(1, args.rounds + 1):
    for width, mode, n in cases:
        requests = min(80000, 196608 // n)
        for build, binary in builds:
            start = time.perf_counter_ns()
            run(binary, n, requests, mode, width)
            elapsed = time.perf_counter_ns() - start
            out.writerow((trial, width, mode, n, requests, build, round(elapsed / requests, 2)))
            sys.stdout.flush()
    builds.reverse()
    cases.reverse()
