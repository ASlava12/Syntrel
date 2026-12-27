"""Feed fixed-size JSON Lines through a pipe or a temporary file."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import json
import math
import os
import statistics
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def capture(stream):
    # Drain even unexpected output so a full pipe cannot block the reader.
    # Retain only a diagnostic prefix. A valid summary is a single short line.
    prefix = stream.read(4096)
    while stream.read(65536):
        pass
    return prefix


def build_meter(work):
    if not sys.platform.startswith("linux"):
        return None
    meter = Path(work) / "benchmark-wait"
    subprocess.run(["cc", "-O2", Path(__file__).with_name("benchmark-wait.c"), "-o", meter], check=True)
    return meter


def measure(command, block, mib, expected, path, meter=None):
    if path is not None:
        command = [*command, path]
    started = time.monotonic()
    with ThreadPoolExecutor(max_workers=2) as readers, ExitStack() as stack:
        launch = command
        keep = ()
        if meter:
            # Keep the measurement separate from the application's output.
            r, w = os.pipe()
            report = stack.enter_context(os.fdopen(r, "rb"))
            sender = stack.enter_context(os.fdopen(w, "wb"))
            keep = (w,)
            launch = [meter, str(w), *command]
        p = stack.enter_context(subprocess.Popen(
            launch, stdin=subprocess.PIPE if path is None else subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, pass_fds=keep))
        if meter:
            sender.close()
        try:
            stdout = readers.submit(capture, p.stdout)
            stderr = readers.submit(capture, p.stderr)
            broken = False
            if p.stdin is not None:
                try:
                    with p.stdin:
                        for _ in range(mib):
                            p.stdin.write(block)
                except BrokenPipeError:
                    broken = True
            # communicate()/wait() would reap the child before wait4 could
            # collect its own peak RSS, independent of previous samples.
            _, status, usage = os.wait4(p.pid, 0)
            p.returncode = os.waitstatus_to_exitcode(status)
            elapsed = time.monotonic() - started
            out, err = stdout.result(), stderr.result()
        except BaseException:
            if p.returncode is None:
                p.kill()
                p.wait()
            raise
        status, peak, writes = p.returncode, usage.ru_maxrss, usage.ru_oublock
        if meter:
            data = report.read().split()
            if status or len(data) != 3:
                raise RuntimeError(("benchmark-wait failed", status, data, err))
            child_status, peak, writes = map(int, data)
            status = os.waitstatus_to_exitcode(child_status)
        if broken or status or err or out != expected:
            raise RuntimeError((command, status, out, err, "early close" if broken else ""))
    rss = peak / (1024**2 if sys.platform == "darwin" else 1024)
    return elapsed * 1000, rss, writes


TOKENS = {
    "ascii": b"a",
    "unicode": "树🌳".encode(),
    "escaped": b"\\n",
    "mixed": b"a\\n",
    "hex": b"\\u00e9",
    "surrogate": b"\\ud83c\\udf33",
}


def make_block(size, fields, token):
    extra = b"".join(b'"k%d":"v",' % i for i in range(fields - 2))
    block = bytearray()
    for level in ("DEBUG", "INFO", "WARN", "ERROR"):
        header = b'{"level":"' + level.encode() + b'",' + extra + b'"message":"'
        available = size - len(header) - 3
        if available < 0:
            raise ValueError(f"{fields} fields do not fit in {size} bytes")
        count, padding = divmod(available, len(token))
        row = header + token * count + b"a" * padding + b'"}\n'
        decoded = json.loads(row)
        if len(decoded) != fields or decoded["level"] != level or len(row) != size:
            raise ValueError("invalid test row")
        block.extend(row)
    return bytes(block) * (1024**2 // len(block))


def measure_work(cli, program, row):
    """Minimum cumulative list budget for a single INFO record, including CLI overhead."""
    def fits(limit):
        result = subprocess.run([cli, "start", "--steps", "100000000", "--list-work-bytes",
                                 str(limit), program], input=row, capture_output=True, timeout=30)
        if result.returncode == 0 and not result.stderr and result.stdout == b'{"debug":0,"info":1,"warn":0,"error":0}\n':
            return True
        if result.returncode == 1 and not result.stdout and b"E_LIMIT" in result.stderr and b"List work" in result.stderr:
            return False
        raise RuntimeError(result)

    low, high = 0, 1024**2
    if not fits(high):
        raise RuntimeError("single-record work budget exceeds search range")
    while low + 1 < high:
        middle = (low + high) // 2
        if fits(middle):
            high = middle
        else:
            low = middle
    return high


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    root = Path(__file__).resolve().parents[1]
    parser.add_argument("--cli", type=Path, default=root / "build/compiler/syntrel")
    parser.add_argument("--file", action="store_true", help="read a temporary JSONL file instead of a pipe")
    parser.add_argument("--mib", type=int, nargs="+", default=[1])
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--samples", action="store_true", help="print each measurement in CSV format instead of the summary")
    parser.add_argument("--measure-work", action="store_true",
                        help="report the minimum list work budget for one INFO row instead of timing")
    parser.add_argument("--warmup", action="store_true", help="check one untimed sample per mode before the series")
    parser.add_argument("--record-bytes", type=int, default=1024, choices=[64, 128, 256, 512, 1024, 2048, 4096, 8192])
    parser.add_argument("--profile", choices=TOKENS, default="ascii")
    parser.add_argument("--fields", type=int, default=2)
    baseline = parser.add_mutually_exclusive_group()
    baseline.add_argument("--baseline", type=Path, help="previous AOT binary with sufficient input and work limits")
    baseline.add_argument("--baseline-cli", type=Path, help="build a reference AOT binary with the same source and explicit legacy budgets")
    parser.add_argument("--modes", nargs="+", choices=["python", "start", "start-jit", "aot"],
                        default=["python", "start", "start-jit", "aot"])
    args = parser.parse_args()
    if min(args.mib) < 1 or args.runs < 1:
        parser.error("positive MiB and runs required")
    if not (sys.platform == "darwin" or sys.platform.startswith("linux")):
        parser.error("unsupported ru_maxrss units on this platform")
    program = root / "examples/working/log_summary.lsyn"
    if not 2 <= args.fields <= args.record_bytes:
        parser.error("choose at least 2 fields that fit in a record")
    try:
        block = make_block(args.record_bytes, args.fields, TOKENS[args.profile])
    except ValueError as exc:
        parser.error(str(exc))
    if args.measure_work:
        amount = measure_work(args.cli, program, block[args.record_bytes:2*args.record_bytes])
        print(f"{args.profile}, {args.fields} fields, {args.record_bytes} bytes: list-work-bytes={amount}")
        return
    levels = ["DEBUG", "INFO", "WARN", "ERROR"]
    repeats = 1024**2 // (4 * args.record_bytes)
    # Older baseline compilers still require cumulative quotas.
    work = args.record_bytes * 2 + args.fields * 128 + 2048
    options = ["--steps", str(max(args.mib) * 1000000000),
               "--list-work-bytes", str(max(512 * 1024**2, max(args.mib) * repeats * 4 * work)),
               "--file-io-bytes", str(max(args.mib) * len(block))]
    with tempfile.TemporaryDirectory() as work:
        meter = build_meter(work)
        binary = Path(work) / "summary"
        if "aot" in args.modes:
            subprocess.run([args.cli, "build", program, binary], check=True)
        commands = {}
        if args.baseline_cli:
            reference = Path(work) / "reference"
            subprocess.run([args.baseline_cli, "build", *options, program, reference], check=True)
            commands["baseline"] = [reference]
        elif args.baseline:
            commands["baseline"] = [args.baseline.resolve()]
        for mode in args.modes:
            if mode == "aot":
                commands[mode] = [binary]
            elif mode == "python":
                commands[mode] = [sys.executable, root / "compiler/tests/log_reference.py"]
            else:
                commands[mode] = [args.cli, mode, program]
        source = "file" if args.file else "pipe"
        if args.samples:
            print("input,profile,record_bytes,fields,mode,MiB,run,ms,peak_RSS_MiB,block_outputs,binary_bytes")
        else:
            print(f"input={source}, warmup={args.warmup}, {args.profile}, {args.fields} fields, {args.runs} runs, {args.record_bytes} bytes per record including LF")
            print("mode          MiB   median_ms      p95_ms   max_RSS_MiB    total_block_outputs       MiB/s")
        for mib in args.mib:
            path = None
            if args.file:
                path = Path(work) / "events.jsonl"
                with path.open("wb") as stream:
                    for _ in range(mib):
                        stream.write(block)
            expected = (json.dumps({k.lower(): repeats * mib for k in levels}, separators=(",", ":"))+"\n").encode()
            samples = {mode: [] for mode in commands}
            if args.warmup:
                for command in commands.values():
                    measure(command, block, mib, expected, path, meter)
            order = list(commands)
            for i in range(args.runs):
                for mode in order:
                    sample = measure(commands[mode], block, mib, expected, path, meter)
                    if args.samples:
                        ms, rss, writes = sample
                        size = Path(commands[mode][0]).stat().st_size if mode in ("aot", "baseline") else ""
                        print(f"{source},{args.profile},{args.record_bytes},{args.fields},{mode},{mib},"
                              f"{i+1},{ms:.3f},{rss:.4f},{writes},{size}", flush=True)
                    else:
                        samples[mode].append(sample)
                order = order[1:] + order[:1]
            if args.samples:
                continue
            for mode, rows in samples.items():
                times, rss, writes = zip(*rows)
                p95 = sorted(times)[math.ceil(len(times) * .95)-1]
                median = statistics.median(times)
                print(f"{mode:10} {mib:6} {median:11.2f} {p95:11.2f} "
                      f"{max(rss):13.2f} {sum(writes):22} {1000*mib/median:11.2f}", flush=True)


if __name__ == "__main__":
    main()
