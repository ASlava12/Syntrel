"""Measure checkpoint rotation with contiguous and vectored output."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import zlib


def encode(value):
    return json.dumps(value, separators=(",", ":")).encode()


def fixture(count):
    pages, blocks = [], bytearray()
    for start in range(0, count, 64):
        pairs = [dict(key=f"k{i:05}", value="x" * 480) for i in range(start, start + 64)]
        block = encode(pairs)
        pages.append(dict(first=pairs[0]["key"], start=len(blocks), size=len(block), sum=zlib.adler32(block)))
        blocks.extend(block)
    catalog = encode(pages)
    header = f"KVC1:{len(catalog)}:{zlib.adler32(catalog)}\n".encode().ljust(64)
    blocks.extend(b"KVC1-END\n")
    for seq in range(1, 513):
        body = encode(dict(seq=seq, op="put", key="k00000", value=str(seq)))
        blocks.extend(str(zlib.adler32(body)).encode() + b"\t" + body + b"\n")
    return header + catalog + blocks


def measure(app, db):
    start = time.perf_counter_ns()
    with subprocess.Popen([app, db, "put", "k00001", "new"]) as child:
        _, status, usage = os.wait4(child.pid, 0)
        elapsed = (time.perf_counter_ns() - start) / 1e6
        child.returncode = os.waitstatus_to_exitcode(status)
        if child.returncode:
            raise RuntimeError((app, child.returncode))
    return f"{elapsed:.4f}", usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024)


def main(before, after):
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["keys", "round", "version", "ms", "peak_bytes", "output_bytes"])
    with tempfile.TemporaryDirectory() as work:
        db = Path(work) / "current"
        for count in (2048, 16384):
            data = fixture(count)
            expected = None
            cases = [("598", before), ("599", after)]
            for turn in range(13):
                for version, app in cases:
                    db.write_bytes(data)
                    elapsed, peak = measure(app, db)
                    raw = db.read_bytes()
                    if expected is None:
                        expected = raw
                    assert expected == raw and raw.endswith(b"KVC1-END\n")
                    if turn:
                        out.writerow([count, turn, version, elapsed, peak, len(raw)])
                    else:
                        result = subprocess.check_output([app, db, "get-many", "k00000", "k00001", f"k{count-1:05}"])
                        assert json.loads(result) == ["512", "new", "x" * 480]
                cases.reverse()


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
