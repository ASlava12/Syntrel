"""Measure whole-process wc runs on macOS and Linux, including startup."""
import argparse
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time


def measure(command):
    start = time.perf_counter_ns()
    with subprocess.Popen(command, stdout=subprocess.DEVNULL) as child:
        _, status, usage = os.wait4(child.pid, 0)
        child.returncode = os.waitstatus_to_exitcode(status)
        if child.returncode:
            raise subprocess.CalledProcessError(child.returncode, command)
    elapsed = (time.perf_counter_ns() - start) / 1e6
    rss = usage.ru_maxrss / (1024**2 if sys.platform == "darwin" else 1024)
    return elapsed, rss, usage.ru_oublock


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    root = Path(__file__).resolve().parents[1]
    parser.add_argument("--cli", type=Path, default=root / "build/compiler/new-lang")
    parser.add_argument("--runs", type=int, default=11)
    parser.add_argument("--mib", type=int, default=4)
    args = parser.parse_args()
    if args.mib < 1:
        parser.error("--mib must be positive")
    if args.runs < 1:
        parser.error("--runs must be positive")
    if sys.platform != "darwin" and not sys.platform.startswith("linux"):
        parser.error("unsupported ru_maxrss units on this platform")
    source = root / "examples/working/wc.lang"
    with tempfile.TemporaryDirectory() as work:
        data = Path(work) / "input.bin"
        block = bytes(range(256)) * 4096
        with data.open("wb") as stream:
            for _ in range(args.mib):
                stream.write(block)
        size = args.mib * len(block)
        binary = Path(work) / "counter"
        subprocess.run([args.cli, "build", source, binary], check=True)
        commands = {
            "wc": ["wc", "-lc", data],
            "interpreter": [args.cli, "start", source, data],
            "JIT": [args.cli, "start-jit", source, data],
            "AOT": [binary, data],
        }
        samples = {name: [] for name in commands}
        for name, command in commands.items():
            output = subprocess.check_output(command).split()
            if output[:2] != [str(size // 256).encode(), str(size).encode()]:
                raise RuntimeError(f"unexpected {name} counts: {output}")
        for _ in range(args.runs):
            for name, command in commands.items():
                samples[name].append(measure(command))
        print(f"{args.runs} runs per mode, {args.mib} MiB input, AOT binary {binary.stat().st_size} bytes")
        print("mode            median_ms   max_RSS_MiB   total_block_outputs")
        for name, rows in samples.items():
            elapsed, rss, writes = zip(*rows)
            print(f"{name:14} {statistics.median(elapsed):10.3f} {max(rss):13.2f} {sum(writes):21}")


if __name__ == "__main__":
    main()
