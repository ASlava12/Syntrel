"""Compare two AOT builds of parser.lsyn on the same HTTP frames."""
import argparse
import csv
from pathlib import Path
import subprocess
import sys
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("before", type=Path)
parser.add_argument("after", type=Path)
parser.add_argument("--rounds", type=int, default=6, help="pairs per field size (default: 6)")
parser.add_argument("--reverse", action="store_true", help="start with the after build")
parser.add_argument("--window", action="store_true", help="measure field_window.lsyn with a smaller batch for scalar scans")
args = parser.parse_args()
if args.rounds < 1:
    parser.error("--rounds must be positive")
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(("round", "field_bytes", "requests", "build", "ns_per_request"))
programs = [("before", args.before.resolve()), ("after", args.after.resolve())]
if args.reverse:
    programs.reverse()
sizes = [(8, 750000), (128, 750000), (1024, 500000), (8192, 100000)]
if args.window:
    sizes = [(width, min(750000, 16777216 // width)) for width, _ in sizes]
for _, binary in programs:
    subprocess.run([binary, "128", "1000"], check=True, timeout=30)
for trial in range(args.rounds):
    for width, count in sizes:
        for name, binary in programs:
            start = time.perf_counter_ns()
            subprocess.run([binary, str(width), str(count)], check=True, timeout=60)
            elapsed = time.perf_counter_ns() - start
            out.writerow((trial + 1, width, count, name, round(elapsed / count, 2)))
            sys.stdout.flush()
    programs.reverse()
    sizes.reverse()
