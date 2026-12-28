"""Time utf8_check.lsyn on identical, warm files of about 8 MiB each."""
import argparse
import csv
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    args = parser.parse_args()
    binaries = [("before", args.before.resolve()), ("after", args.after.resolve())]
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(("sample", "bytes", "pair", "build", "ms"))
    samples = {
        "ascii": "GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n",
        "cyrillic": "Привет, мир!\n",
        "cjk": "漢字かな交じり文。\n",
        "devanagari": "नमस्ते दुनिया।\n",
        "emoji": "🌍🌎🌏\n",
        "mixed": "2026-12-28\tМосква → 東京\t200 OK 🌍\n",
    }
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "sample.txt"
        for name, line in samples.items():
            unit = line.encode()
            repeats = (8 * 1024 * 1024) // len(unit)
            size = path.write_bytes(unit * repeats)
            expected = f"{len(line) * repeats} scalars, {size} bytes\n".encode()
            for pair in range(7):
                for label, binary in (reversed(binaries) if pair % 2 else binaries):
                    start = time.perf_counter_ns()
                    result = subprocess.run([binary, path], capture_output=True, check=True, timeout=30)
                    elapsed = time.perf_counter_ns() - start
                    if result.stdout != expected or result.stderr:
                        raise ValueError((name, label, expected, result.stdout, result.stderr))
                    if pair:
                        out.writerow((name, size, pair, label, elapsed / 1e6))


if __name__ == "__main__":
    main()
