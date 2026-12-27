"""Compare the same state and suffix with and without a writable checkpoint."""
import argparse
import csv
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import time
import zlib

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("binary", type=Path)
args = parser.parse_args()
app = args.binary.resolve()


def measure(command, output=b""):
    start = time.perf_counter_ns()
    actual = subprocess.check_output([app, *command])
    elapsed = (time.perf_counter_ns() - start) / 1e6
    if actual != output:
        raise RuntimeError((command, actual))
    return f"{elapsed:.4f}"


def frame(seq, key, value):
    body = json.dumps(dict(seq=seq, op="put", key=key, value=value), separators=(",", ":")).encode()
    return str(zlib.adler32(body)).encode() + b"\t" + body + b"\n"


writer = csv.writer(sys.stdout, lineterminator="\n")
writer.writerow(["keys", "tail", "round", "layout", "command", "ms"])
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    plain, indexed = root / "plain", root / "indexed"
    for size in (1024, 8192):
        rows = [dict(op="put", key=f"k{i:05}", value=f"v{i}") for i in range(size)]
        random.Random(596).shuffle(rows)
        subprocess.run([app, plain, "batch"], input=json.dumps(rows).encode(), check=True)
        for turn in range(13):
            elapsed = measure([plain, "checkpoint", indexed])
            if turn:
                writer.writerow([size, 0, turn, "journal", "checkpoint", elapsed])
            if turn < 12:
                indexed.unlink()
        for tail in (0, 32, 512):
            # Private fixtures have no live writers. Use the same keys and
            # values, accounting for the original journal's initial B1 row.
            fixtures = {}
            for layout, src, count in (("journal", plain, 1), ("checkpoint", indexed, 0)):
                data = src.read_bytes() + b"".join(frame(count + 1 + i, f"k{i:05}", f"t{i}") for i in range(tail))
                fixtures[layout] = data, count + tail + 1
            cases = [(layout, op) for layout in fixtures for op in ("get", "put")]
            for turn in range(13):
                for layout, op in cases[turn % 4:] + cases[:turn % 4]:
                    data, seq = fixtures[layout]
                    target = root / "current"
                    target.write_bytes(data)
                    if op == "get":
                        elapsed = measure([target, op, f"k{size-1:05}"], f"v{size-1}\n".encode())
                    else:
                        elapsed = measure([target, op, "extra", "next"])
                        if layout == "checkpoint" and tail == 512 and target.read_bytes().endswith(b"KVC1-END\n"):
                            measure([target, "get", "extra"], b"next\n")
                            measure([target, "get", "k00511"], b"t511\n")
                        elif target.read_bytes() != data + frame(seq, "extra", "next"):
                            raise RuntimeError("incorrect append")
                    if turn:
                        writer.writerow([size, tail, turn, layout, op, elapsed])
        plain.unlink()
        indexed.unlink()
