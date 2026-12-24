"""Measure short pipe reads with one outstanding 4 KiB request at a time."""
import argparse
import os
from pathlib import Path
import select
import statistics
import subprocess
import sys
import tempfile
import time


def measure(binary, size):
    block = bytes(range(256)) * 16
    start = time.perf_counter()
    with subprocess.Popen([binary], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, bufsize=0) as child:
        try:
            for _ in range(size // len(block)):
                pending = block
                while pending:
                    n = child.stdin.write(pending)
                    if not n:
                        raise RuntimeError("pipe stalled")
                    pending = pending[n:]
                received = bytearray()
                while len(received) < len(block):
                    if not select.select([child.stdout], [], [], 5)[0]:
                        raise RuntimeError("filter waited for the next request")
                    data = child.stdout.read(len(block) - len(received))
                    if not data:
                        raise RuntimeError("unexpected EOF")
                    received.extend(data)
                if received != block:
                    raise RuntimeError("binary payload changed")
            child.stdin.close()
            _, status, usage = os.wait4(child.pid, 0)
            child.returncode = os.waitstatus_to_exitcode(status)
            elapsed = time.perf_counter() - start
            if child.returncode or child.stdout.read() or child.stderr.read() != f"{size} bytes\n".encode():
                raise RuntimeError("incorrect byte count or exit status")
        finally:
            if child.poll() is None:
                child.kill()
    rss = usage.ru_maxrss / (1024**2 if sys.platform == "darwin" else 1024)
    return elapsed * 1000, (usage.ru_utime + usage.ru_stime) * 1000, rss, usage.ru_oublock


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, default=root / "build/compiler/new-lang")
    parser.add_argument("--runs", type=int, default=11)
    parser.add_argument("--mib", type=int, default=32)
    parser.add_argument("--baseline", type=Path, help="previous AOT filter with a 4 MiB read size")
    args = parser.parse_args()
    if args.runs < 1 or args.mib < 1:
        parser.error("runs and mib must be positive")
    if not (sys.platform == "darwin" or sys.platform.startswith("linux")):
        parser.error("unsupported ru_maxrss units on this platform")
    size = args.mib * 1024**2
    source = (root / "examples/working/byte_filter.lang").read_text()
    if source.count("stdin.chunks()") != 1:
        raise RuntimeError("update chunk size selection for the current byte_filter example")
    with tempfile.TemporaryDirectory() as work:
        binaries = {}
        if args.baseline:
            binaries["baseline"] = args.baseline.resolve()
        for kib in (None, 64, 4096):
            binary = Path(work) / f"filter{kib}"
            program = binary.with_suffix(".lang")
            program.write_text(source if kib is None else source.replace(
                "stdin.chunks()", f"stdin.chunks(size = {kib * 1024})"))
            subprocess.run([args.cli, "build", program, binary], check=True)
            binaries["auto" if kib is None else f"{kib} KiB"] = binary
        rows = {name: [] for name in binaries}
        for _ in range(args.runs):
            for name, binary in binaries.items():
                rows[name].append(measure(binary, size))
        print(f"{args.runs} runs, {args.mib} MiB per run, 4 KiB requests")
        print("read size    wall_ms   child_cpu_ms   max_RSS_MiB   total_block_outputs")
        for name, samples in rows.items():
            wall, cpu, rss, writes = zip(*samples)
            print(f"{name:10} {statistics.median(wall):9.2f} {statistics.median(cpu):14.2f}"
                  f" {max(rss):13.2f} {sum(writes):21}")


if __name__ == "__main__":
    main()
