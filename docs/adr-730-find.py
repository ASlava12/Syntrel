"""Compare two AOT builds of adr-730-find.lsyn. Colons outside the range must be ignored."""
import csv
from pathlib import Path
import subprocess
import sys
import time

apps = [("before", Path(sys.argv[1]).resolve()), ("after", Path(sys.argv[2]).resolve())]
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(("length", "case", "direction", "pair", "build", "ns_per_call"))
for length in (1, 4, 7, 8, 16, 17, 128, 8192):
    for case in ("miss", "first", "last"):
        if length == 1 and case == "last":
            continue
        data = bytearray(b":" + b"x" * length + b":")
        if case != "miss":
            data[1 if case == "first" else length] = ord(":")
        rounds = 2_000_000 if length < 128 else 500_000 if length == 128 else 100_000
        for direction in ("forward", "reverse"):
            search = data.find if direction == "forward" else data.rfind
            expected = max(0, search(b":", 1, length + 1)) * rounds
            for pair in range(9):
                for name, app in (apps if pair % 2 else reversed(apps)):
                    start = time.perf_counter_ns()
                    value = subprocess.check_output([app, data.decode(), str(rounds), direction], timeout=15)
                    elapsed = time.perf_counter_ns() - start
                    if int(value) != expected:
                        raise ValueError(f"{name} returned {value!r} instead of {expected}")
                    if pair:
                        out.writerow((length, case, direction, pair, name, elapsed / rounds))
