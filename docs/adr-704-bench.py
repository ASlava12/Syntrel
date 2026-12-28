"""Compare two AOT builds of adr-704-decode.lsyn. Timings include process startup."""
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
    out.writerow(("unit", "bytes", "iterations", "pair", "build", "ns_per_iteration"))
    for unit in ["GET", "alpha.test", "a", "Привет", "漢字", "🌍", "тест abc 💡"]:
        if unit in ("GET", "alpha.test"):
            text, iterations = unit, 2_000_000
        else:
            width = len(unit.encode())
            text, iterations = unit * ((4096 + width - 1) // width), 12_000
        for pair in range(7):
            for name, binary in (reversed(binaries) if pair % 2 else binaries):
                start = time.perf_counter_ns()
                subprocess.run([binary, text, str(iterations)], check=True)
                ns = (time.perf_counter_ns() - start) / iterations
                if pair:
                    out.writerow((unit, len(text.encode()), iterations, pair, name, round(ns, 3)))


if __name__ == "__main__":
    main()
