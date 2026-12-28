"""Measure header construction for alternating lengths, runs of four and a fixed length."""
import argparse
import csv
from pathlib import Path
import subprocess
import sys
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("before", type=Path)
parser.add_argument("after", type=Path)
args = parser.parse_args()
programs = {"before": args.before.resolve(), "after": args.after.resolve()}
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(("round", "group", "requests", "mode", "ns_per_request"))
modes = list(programs)
rounds = 2_000_000
groups = [1, 4, rounds]
for mode in modes:
    subprocess.run([programs[mode], "4", "1000"], check=True, timeout=30)
for trial in range(6):
    for group in groups:
        for mode in modes:
            start = time.perf_counter_ns()
            subprocess.run([programs[mode], str(group), str(rounds)], check=True, timeout=60)
            elapsed = time.perf_counter_ns() - start
            out.writerow((trial + 1, group, rounds, mode, round(elapsed / rounds, 2)))
    modes.reverse()
    groups.reverse()
