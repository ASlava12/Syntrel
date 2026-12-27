"""Measure elapsed time and per-process peak RSS for B1 creation and replay."""
import argparse
import csv
import json
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import time
import zlib

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("binaries", type=Path, nargs="+")
parser.add_argument("--shuffle", action="store_true", help="permute the input keys with a fixed seed")
parser.add_argument("--mixed", action="store_true", help="also update and delete disjoint quarters, then restore half the deleted keys")
args = parser.parse_args()
apps = [path.resolve() for path in args.binaries]
if sys.platform not in ("darwin", "linux"):
    parser.error("peak RSS measurement requires macOS or Linux")


def measure(command, data, expected):
    with tempfile.TemporaryFile() as source, tempfile.TemporaryFile() as output:
        source.write(data)
        source.seek(0)
        start = time.perf_counter_ns()
        with subprocess.Popen(command, stdin=source, stdout=output) as child:
            _, status, usage = os.wait4(child.pid, 0)
            elapsed = (time.perf_counter_ns() - start) / 1e6
            child.returncode = os.waitstatus_to_exitcode(status)
        output.seek(0)
        if child.returncode or output.read() != expected:
            raise RuntimeError(command)
        return f"{elapsed:.4f}", usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024)


writer = csv.writer(sys.stdout, lineterminator="\n")
writer.writerow(["keys", "round", "binary", "batch_ms", "batch_rss_bytes", "replay_ms", "replay_rss_bytes"])
with tempfile.TemporaryDirectory() as work:
    path = Path(work) / "journal"
    for size in (64, 1024, 8192):
        changes = [dict(op="put", key=f"k{i:05}", value=f"v{i}") for i in range(size)]
        if args.shuffle:
            random.Random(589).shuffle(changes)
        if args.mixed:
            keys = [item["key"] for item in changes]
            changes.extend(dict(op="put", key=k, value="updated-" + k) for k in keys[::4])
            changes.extend(dict(op="delete", key=k) for k in keys[1::4])
            changes.extend(dict(op="put", key=k, value="restored-" + k) for k in keys[1::8])
            # Independent final-state check outside the timed interval.
            model = {}
            for change in changes:
                if change["op"] == "delete":
                    del model[change["key"]]
                else:
                    model[change["key"]] = change["value"]
        payload = json.dumps(changes, separators=(",", ":")).encode()
        # Change.value is optional on input. B1 emits None explicitly.
        encoded = [dict(item, value=item.get("value")) for item in changes]
        canonical = json.dumps(encoded, separators=(",", ":")).encode()
        body = b'B1:{"seq":1,"changes":' + canonical + b'}'
        expected = str(zlib.adler32(body)).encode() + b"\t" + body + b"\n"
        for turn in range(13):
            for j in range(len(apps)):
                i = (j + turn) % len(apps)
                path.touch()
                write = measure([apps[i], path, "batch"], payload, b"")
                if path.read_bytes() != expected:
                    raise RuntimeError("unexpected B1 frame")
                replay = measure([apps[i], path, "get", changes[-1]["key"]], b"", (changes[-1]["value"] + "\n").encode())
                if args.mixed and not turn:
                    for offset in range(0, size, 512):
                        group = keys[offset:offset + 512]
                        found = subprocess.check_output([apps[i], path, "get-many", *group])
                        if json.loads(found) != [model.get(k) for k in group]:
                            raise RuntimeError("unexpected values after mixed batch")
                path.unlink()
                if turn:
                    writer.writerow([size, turn, i, *write, *replay])
