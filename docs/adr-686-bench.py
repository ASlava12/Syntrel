"""Alternate two AOT builds of adr-686-parse.lsyn, checking every process result."""
import argparse
import csv
from pathlib import Path
import subprocess
import sys
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("before", type=Path)
parser.add_argument("after", type=Path)
parser.add_argument("--float", action="store_true", help="Use Float[64] cases from ADR 688")
args = parser.parse_args()
programs = [("before", args.before.resolve()), ("after", args.after.resolve())]
cases = [
    ("port", "8080", 2_000_000, "ok"),
    ("ten", "1234567890", 2_000_000, "ok"),
    ("max", str(2**64 - 1), 2_000_000, "ok"),
    ("overflow", str(2**64), 2_000_000, "range"),
    ("suffix", str(2**64) + "x", 2_000_000, "syntax"),
    ("zeros", "+" + "0" * 1000 + "1", 50_000, "ok"),
    ("long", "9" * 1000, 50_000, "range"),
]
if args.float:
    cases = [
        ("decimal", "1.25", 2_000_000, "ok"),
        ("exponent", "-1.25e1", 2_000_000, "ok"),
        ("precise", "1.2345678901234567", 2_000_000, "ok"),
        ("overflow", "1e309", 2_000_000, "range"),
        ("suffix", "1.25x", 5_000_000, "syntax"),
    ]
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(("round", "case", "count", "build", "ns_per_parse"))
for _, program in programs:
    subprocess.run([program, "1", "1000"], check=True, stdout=subprocess.DEVNULL, timeout=30)
for trial in range(6):
    for name, text, count, kind in cases:
        expected = f"{count if kind == 'ok' else 0} {count if kind == 'syntax' else 0}\n"
        for label, program in programs:
            start = time.perf_counter_ns()
            actual = subprocess.check_output([program, text, str(count)], text=True, timeout=60)
            elapsed = time.perf_counter_ns() - start
            if actual != expected:
                raise ValueError((label, name, actual, expected))
            out.writerow((trial + 1, name, count, label, round(elapsed / count, 2)))
    programs.reverse()
    cases.reverse()
