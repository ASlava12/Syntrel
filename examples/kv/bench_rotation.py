"""Measure the triggering write and the next lookup with two KV binaries."""
import csv
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import time
import zlib


def measure(app, *args, output=b""):
    start = time.perf_counter_ns()
    actual = subprocess.check_output([app, *args])
    elapsed = time.perf_counter_ns() - start
    assert actual == output, (args, actual)
    return f"{elapsed/1e6:.4f}"


def frame(i):
    body = json.dumps(dict(seq=i, op="put", key="hot", value=str(i)), separators=(",", ":")).encode()
    return str(zlib.adler32(body)).encode() + b"\t" + body + b"\n"


incremental = sys.argv[-1] == "--incremental"
before, after = map(Path.resolve, map(Path, sys.argv[1:3]))
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(["keys", "tail", "round", "version", "put_ms", "next_get_ms", "bytes"])
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    plain, indexed, target = root / "plain", root / "indexed", root / "current"
    for size in (1024, 8192):
        rows = [dict(op="put", key=f"k{i:05}", value=f"v{i}") for i in range(size)]
        random.Random(597).shuffle(rows)
        subprocess.run([before, plain, "batch"], input=json.dumps(rows).encode(), check=True)
        measure(before, plain, "checkpoint", indexed)
        for count in (32, 512):
            data = indexed.read_bytes() + b"".join(frame(i) for i in range(1, count+1))
            cases = [("597", before), ("598", after)] if incremental else [("596", before), ("597", after)]
            for turn in range(13):
                cases.reverse()
                for version, app in cases:
                    target.write_bytes(data)
                    put = measure(app, target, "put", "extra", "next")
                    get = measure(app, target, "get", "hot", output=f"{count}\n".encode())
                    measure(app, target, "get", "extra", output=b"next\n")
                    measure(app, target, "get", f"k{size-1:05}", output=f"v{size-1}\n".encode())
                    result = target.read_bytes()
                    assert result.endswith(b"KVC1-END\n") == ((incremental or version == "597") and count == 512)
                    if turn:
                        out.writerow([size, count, turn, version, put, get, len(result)])
        plain.unlink()
        indexed.unlink()
