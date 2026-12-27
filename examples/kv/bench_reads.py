"""Measure checkpoint writes after clustered and scattered deletes."""
import argparse
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib

from bench_blocks import encode, fixture, measure


def record(seq, index):
    body = encode(dict(seq=seq, op="delete", key=f"k{index:05}", value=""))
    return str(zlib.adler32(body)).encode() + b"\t" + body + b"\n"


def verify_budget(cli, source, db, raw, expected, reads):
    written = len(expected) - len(raw) if expected.startswith(raw) else len(expected)
    for extra in (0, -1):
        db.write_bytes(raw)
        command = [cli, "start-jit", "--file-io-bytes", str(reads + written + extra),
                   source, db, "put", "k00001", "new"]
        proc = subprocess.run(command, capture_output=True, timeout=120)
        if extra:
            assert proc.returncode == 1 and b"E_LIMIT" in proc.stderr and db.read_bytes() == raw, proc
        else:
            assert proc.returncode == 0 and db.read_bytes() == expected, proc


def main(args):
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["layout", "deletes", "pages", "round", "version", "ms", "peak_bytes", "logical_read_bytes"])
    count = 16384 if args.large else 2048
    base = fixture(count).split(b"KVC1-END\n")[0] + b"KVC1-END\n"
    pages = json.loads(base[64:64 + int(base[:64].split(b":")[1])])
    workloads = [("none", []), ("cluster", range(32)), ("spread", range(0, 2048, 64)),
                 ("cluster", range(256)), ("cluster", range(512))]
    if args.large:
        workloads = [("none", []), ("spread", range(0, count, 64))]
    with tempfile.TemporaryDirectory() as work:
        db = Path(work) / "db"
        for layout, keys in workloads:
            raw = base + b"".join(record(seq, k) for seq, k in enumerate(keys, 1))
            # The whole generation and one 64-byte guard, plus an extra page
            # per historic delete in the original implementation.
            extra = sum(pages[k // 64]["size"] for k in keys)
            touched = len({k // 64 for k in keys})
            if args.bounded:
                cases = [("601", args.before, len(raw) + 64), ("602", args.after, len(raw) + 64)]
            else:
                cases = [("600", args.before, len(raw) + 64 + extra), ("601", args.after, len(raw) + 64)]
            expected = None
            for turn in range(13):
                for version, app, reads in cases:
                    db.write_bytes(raw)
                    elapsed, peak = measure(app, db)
                    result = db.read_bytes()
                    if expected is None:
                        expected = result
                    assert expected == result
                    if turn:
                        out.writerow([layout, len(keys), touched, turn, version, elapsed, peak, reads])
                    else:
                        requested = ["k00000", "k00001", f"k{count-1:05}"]
                        values = json.loads(subprocess.check_output([app, db, "get-many", *requested]))
                        assert values == [None if keys else "x" * 480, "new", "x" * 480]
                        if args.check:
                            cli, before_src, after_src = args.check
                            verify_budget(cli, before_src if app == args.before else after_src, db, raw, result, reads)
                cases.reverse()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("--large", action="store_true", help="16384 keys, including cache overflow")
    parser.add_argument("--bounded", action="store_true", help="compare ADR 601 and 602")
    parser.add_argument("--check", nargs=3, metavar=("CLI", "OLD_SOURCE", "NEW_SOURCE"), type=Path)
    args = parser.parse_args()
    args.before, args.after = args.before.resolve(), args.after.resolve()
    main(args)
