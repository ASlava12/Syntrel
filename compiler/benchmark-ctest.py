"""Cross-check raw CTest transcripts, then replay them to measure AOT RSS."""
import argparse
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import tempfile
import time

# Independent grammar for the CTest result rows emitted by this project.
ROW = re.compile(r"\s*\d+/\d+\s+Test\s+#\d+:\s+(\S(?:.*\S)?)\s+\.+\s*"
                 r"(Passed|\*\*\*(?:Timeout|Failed|Skipped))\s+(\d+)\.(\d{2})\s+sec\s*")


def oracle(data):
    summary = dict(passed=0, failed=0, skipped=0, slowest="", centiseconds=0)
    for line in data.decode().splitlines():
        match = ROW.fullmatch(line)
        if not match:
            if re.match(r"\s*\d+/\d+\s+Test\s+#", line):
                raise ValueError(f"unsupported CTest result: {line[:100]}")
            continue
        name, status, seconds, fraction = match.groups()
        elapsed = int(seconds)*100 + int(fraction)
        summary[{"Passed": "passed", "***Skipped": "skipped"}.get(status, "failed")] += 1
        if not summary["slowest"] or elapsed > summary["centiseconds"]:
            summary.update(slowest=name, centiseconds=elapsed)
    if not summary["slowest"]:
        raise ValueError("no CTest result rows")
    return summary


def verify(result, out, err, expected):
    if result or err or json.loads(out) != expected:
        raise AssertionError((result, out[:500], err[:500], expected))


def replay(binary, corpus, count, expected):
    # Only the small diagnostic and summary streams use temporary storage.
    with tempfile.TemporaryFile() as output, tempfile.TemporaryFile() as errors:
        started = time.monotonic()
        with subprocess.Popen([binary], stdin=subprocess.PIPE, stdout=output, stderr=errors) as p:
            try:
                with p.stdin:
                    for _ in range(count):
                        p.stdin.write(corpus)
            except BrokenPipeError:
                pass
            _, status, usage = os.wait4(p.pid, 0)
            p.returncode = os.waitstatus_to_exitcode(status)
        elapsed = time.monotonic()-started
        output.seek(0)
        errors.seek(0)
        verify(p.returncode, output.read(), errors.read(), expected)
        return elapsed, usage.ru_maxrss / (1024**2 if sys.platform == "darwin" else 1024)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path, nargs="+")
    parser.add_argument("--cli", default="syntrel")
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--runs", type=int, default=3)
    args = parser.parse_args()
    if args.repeat < 1 or args.runs < 1:
        parser.error("repeat and runs must be positive")
    source = Path(__file__).resolve().parents[1] / "examples/working/ctest_summary.lsyn"
    chunks = [log.read_bytes() for log in args.logs]
    corpus = b"".join(chunk if chunk.endswith(b"\n") else chunk+b"\n" for chunk in chunks)
    size = len(corpus) * args.repeat
    expected = oracle(corpus)
    for key in ("passed", "failed", "skipped"):
        expected[key] *= args.repeat
    with tempfile.TemporaryDirectory() as work:
        binary = Path(work)/"summary"
        options = ["--steps", str(max(1000000, size*100)), "--file-io-bytes", str(size),
                   "--list-work-bytes", str(max(512*1024**2, size*32))]
        subprocess.run([args.cli, "build", *options, source, binary], timeout=60, check=True)
        for log, chunk in zip(args.logs, chunks):
            reference = oracle(chunk)
            for cmd in ([args.cli, "start", *options, source], [args.cli, "start-jit", *options, source], [binary]):
                p = subprocess.run(cmd, input=chunk, capture_output=True, timeout=120)
                verify(p.returncode, p.stdout, p.stderr, reference)
            print(log.name, reference, flush=True)
        timings = [replay(binary, corpus, args.repeat, expected) for _ in range(args.runs)]
        print(json.dumps(dict(bytes=size, repeat=args.repeat, result=expected, samples=timings,
                              median_seconds=statistics.median(t for t, _ in timings),
                              max_rss_mib=max(rss for _, rss in timings))))


if __name__ == "__main__":
    main()
