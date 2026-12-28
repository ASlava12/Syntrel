"""Measure two worker_report binaries on the same expanded run.py sample."""
import argparse
import statistics
import subprocess
import time
from pathlib import Path


def expanded(path):
    header, *rows = path.read_text().splitlines()
    if not rows or not header.startswith("round,"):
        raise ValueError("expected run.py data with a round column")
    records = [row.split(",", 1) for row in rows]
    stride = max(int(n) for n, _ in records)
    lines = [header]
    for i in range(40):
        lines.extend(f"{int(n) + i * stride},{rest}" for n, rest in records)
    return ("\n".join(lines) + "\n").encode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("sample", type=Path)
    args = parser.parse_args()
    binaries = [args.before.resolve(), args.after.resolve()]
    data = expanded(args.sample)
    expected = None
    samples = [[], []]
    for pair in range(13):
        for i in (pair % 2, 1 - pair % 2):
            start = time.perf_counter_ns()
            result = subprocess.check_output([binaries[i]], input=data, timeout=60)
            elapsed = time.perf_counter_ns() - start
            if expected is None:
                expected = result
            if result != expected:
                raise RuntimeError("worker_report output differs")
            if pair:
                samples[i].append(elapsed / 1e6)
    before, after = map(statistics.median, samples)
    wins = sum(a > b for a, b in zip(*samples))
    print("before_ms,after_ms,after_wins,pairs")
    print(f"{before:.3f},{after:.3f},{wins},{len(samples[0])}")


if __name__ == "__main__":
    main()
