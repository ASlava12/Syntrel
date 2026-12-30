"""Measure compiler RSS for Result specialization or RSS and time for wide lambda inference."""
import argparse
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time


def program(count, inferred, distinct):
    if distinct:
        result = "Result[Int]" if inferred else "Result[Int, T]"
        yield f"function sample[T](value: T) -> {result}:\n    return Err(value)\n"
        for i in range(count):
            yield f"struct Reason{i}:\n    code: Int\n"
            yield f"function query{i}() -> Result[Int, Reason{i}]:\n    return sample(Reason{i}({i}))\n"
    else:
        result = "Result[T]" if inferred else "Result[T, Text]"
        yield (f"function sample[T](value: T) -> {result}:\n"
               '    if value == 0:\n        return Err("zero")\n    return Ok(value)\n')
        for i in range(count):
            yield f"function query{i}() -> Result[Int, Text]:\n    return sample({i})\n"


def returned_tuple(count, inferred):
    names = [f"x{i}" for i in range(count)]
    types = ["Option[Int]" if i % 2 else "Option[Bool]" for i in range(count)]
    parameters = names if inferred else [f"{n}: {t}" for n, t in zip(names, reversed(types))]
    return ("function wrap[T](x: T) -> T:\n    return x\n"
            f"function answer() -> ({', '.join(types)}):\n"
            f"    val pack = ({', '.join(parameters)}) => ({', '.join(reversed(names))})\n"
            f"    return wrap(pack({', '.join(['None'] * count)}))\n")


def peak(cli, source, session):
    # wait4 reports one child, avoiding a cumulative peak across repetitions.
    command = [cli, "check"]
    if session:
        command.append("--session")
    with subprocess.Popen([*command, source], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL) as proc:
        _, status, usage = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
        if proc.returncode:
            raise subprocess.CalledProcessError(proc.returncode, proc.args)
    return usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--counts", nargs="+", type=int, default=[100, 1000, 3000])
    parser.add_argument("--repeat", type=int, default=3)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--distinct", action="store_true")
    mode.add_argument("--returned-tuple", action="store_true",
                      help="vary tuple width under a generic call and include CLI elapsed time")
    parser.add_argument("--session", action="store_true", help="measure the first check in a new compiler session")
    args = parser.parse_args()
    if sys.platform not in ("darwin", "linux"):
        parser.error("RSS units are defined here only for macOS and Linux")
    if min(args.counts) < 1 or args.repeat < 1:
        parser.error("counts and repeat must be positive")
    if args.returned_tuple and min(args.counts) < 2:
        parser.error("returned tuples require at least two parameters")
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "bench.lsyn"
        for count in args.counts:
            for inferred in (False, True):
                if args.returned_tuple:
                    source.write_text(returned_tuple(count, inferred))
                    report = dict(parameters=count)
                else:
                    source.write_text("".join(program(count, inferred, args.distinct)))
                    report = dict(callers=count, instances=count if args.distinct else 1)
                samples, elapsed = [], []
                cli = args.cli.resolve()
                for _ in range(args.repeat):
                    start = time.perf_counter_ns()
                    samples.append(peak(cli, source, args.session))
                    elapsed.append((time.perf_counter_ns() - start) / 1e6)
                report.update(inferred=inferred, session=args.session, rss_bytes=samples,
                              median_mib=round(statistics.median(samples) / 2**20, 1))
                if args.returned_tuple:
                    report.update(elapsed_ms=elapsed, median_ms=round(statistics.median(elapsed), 2))
                print(json.dumps(report))


if __name__ == "__main__":
    main()
