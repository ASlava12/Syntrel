"""Measure peak compiler RSS for shared and distinct Result specializations."""
import argparse
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile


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
    parser.add_argument("--distinct", action="store_true")
    parser.add_argument("--session", action="store_true", help="measure the first check in a new compiler session")
    args = parser.parse_args()
    if sys.platform not in ("darwin", "linux"):
        parser.error("RSS units are defined here only for macOS and Linux")
    if min(args.counts) < 1 or args.repeat < 1:
        parser.error("counts and repeat must be positive")
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "bench.lang"
        for count in args.counts:
            for inferred in (False, True):
                source.write_text("".join(program(count, inferred, args.distinct)))
                samples = [peak(args.cli.resolve(), source, args.session) for _ in range(args.repeat)]
                print(json.dumps(dict(callers=count, instances=count if args.distinct else 1,
                                      inferred=inferred, session=args.session, rss_bytes=samples,
                                      median_mib=round(statistics.median(samples) / 2**20, 1))))


if __name__ == "__main__":
    main()
