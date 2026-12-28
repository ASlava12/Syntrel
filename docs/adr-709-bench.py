"""Measure two native builds of adr-709-record.lsyn, including startup."""
import argparse
import csv
from pathlib import Path
import subprocess
import sys
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    args = parser.parse_args()
    binaries = [("before", args.before.resolve()), ("after", args.after.resolve())]
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(("pair", "build", "ns_per_iteration"))
    iterations = 3_000_000
    for pair in range(13):
        for label, binary in (reversed(binaries) if pair % 2 else binaries):
            start = time.perf_counter_ns()
            subprocess.run([binary, str(iterations)], check=True, timeout=30)
            elapsed = time.perf_counter_ns() - start
            if pair:
                out.writerow((pair, label, elapsed / iterations))


if __name__ == "__main__":
    main()
