"""Measure get-many on a shared snapshot, checking every returned value."""
import csv
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import time

apps = [Path(arg).resolve() for arg in sys.argv[1:]]
if not apps:
    sys.exit("usage: bench_lookup.py KV [KV ...]")
writer = csv.writer(sys.stdout, lineterminator="\n")
writer.writerow(["workload", "round", "binary", "ms"])
with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "journal"
    dest = Path(work) / "snapshot"
    values = {f"k{i:05}": str(i) for i in range(8192)}
    changes = [dict(op="put", key=k, value=v) for k, v in values.items()]
    subprocess.run([apps[0], source, "batch"], input=json.dumps(changes).encode(),
                   check=True, timeout=120)
    subprocess.run([apps[0], source, "snapshot", dest], check=True, timeout=120)
    keys = list(values)
    rng = random.Random(585)
    for name, requested in [
        ("ordered", keys),
        ("random", rng.choices(keys + [k + "!" for k in keys], k=len(keys))),
        ("hot", rng.choices(keys[4096:4160], k=len(keys))),
    ]:
        expected = [values.get(k) for k in requested]
        for turn in range(13):
            for j in range(len(apps)):
                i = (turn + j) % len(apps)
                command = [apps[i], dest, "get-many", *requested]
                start = time.perf_counter_ns()
                proc = subprocess.run(command, capture_output=True, check=True, timeout=120)
                ms = (time.perf_counter_ns() - start) / 1e6
                if proc.stderr or json.loads(proc.stdout) != expected:
                    raise RuntimeError((apps[i], name, turn, proc.stderr))
                if turn:
                    writer.writerow([name, turn, i, f"{ms:.4f}"])
