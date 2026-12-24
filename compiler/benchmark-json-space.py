"""Compare complete JSON CLI runs on small, padded and densely spaced inputs."""
import argparse
from pathlib import Path
import statistics
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("baseline", type=Path)
parser.add_argument("candidate", type=Path)
parser.add_argument("--repeats", type=int, default=7)
parser.add_argument("--strings", action="store_true", help="compare plain and escaped string payloads")
args = parser.parse_args()
source = Path(__file__).resolve().parents[1] / "docs/tutorial/examples/json_users.lang"
options = ["--steps", "10000000"]
small = b'{"users":[]}'
row = b'{"user_id": 1, "name": "a"}'
rows = b'{"users": [' + b", ".join([row] * 40) + b"]}"
inputs = [("small", small, b""), ("rows", rows, "1. a — нет почты\n".encode() * 40),
          ("number", b'{"users":[],"ignored":'.ljust(65535, b"7") + b"}", b""),
          ("spaces", small.ljust(65536), b""), ("mixed", b" \t\r\n" * 16381 + small, b"")]


if args.strings:
    # Let the previous scalar-by-scalar decoder finish the same inputs.
    options = ["--steps", "100000000"]
    inputs = inputs[:2]
    template = b'{"users":[],"ignored":"%s"}'
    for name, part in (("plain", b"a"), ("newline", br"\n"), ("bmp", br"\u0041"),
                       ("pair", br"\ud83d\udca1")):
        text = part * ((65536 - len(template) + 2) // len(part))
        inputs.append((name, (template % text).ljust(65536), b""))


def elapsed(cmd, path, expected):
    started = time.perf_counter_ns()
    result = subprocess.run([*cmd, "--file", path], capture_output=True, timeout=60)
    duration = time.perf_counter_ns() - started
    if result.returncode or result.stderr or result.stdout != expected:
        raise AssertionError((cmd, result))
    return duration / 1e6


with tempfile.TemporaryDirectory() as work:
    path = Path(work) / "data.json"
    modes = {"start": [], "start-jit": [], "AOT-O2": []}
    for i, cli in enumerate((args.baseline, args.candidate)):
        for mode in ("start", "start-jit"):
            modes[mode].append([cli.resolve(), mode, *options, source])
        app = Path(work) / f"users-{i}"
        subprocess.run([cli.resolve(), "build", "-O2", *options, source, app], check=True, timeout=60)
        modes["AOT-O2"].append([app])
    print("mode input bytes baseline_ms candidate_ms (median incl. process startup)", flush=True)
    for name, data, expected in inputs:
        path.write_bytes(data)
        for mode, commands in modes.items():
            samples = [[], []]
            for trial in range(args.repeats + 1):
                for i in (0, 1) if trial % 2 == 0 else (1, 0):
                    ms = elapsed(commands[i], path, expected)
                    if trial:
                        samples[i].append(ms)
            print(mode, name, len(data), *(f"{statistics.median(s):.3f}" for s in samples), flush=True)
