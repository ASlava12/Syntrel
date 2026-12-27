"""Measure cold interface checking with repeated and alternating receiver types."""
import argparse
import os
import sys
from pathlib import Path
import re
import statistics
import subprocess
import tempfile
import time


def example(members, calls, *, declared=False, explicit=False, alternate=False, templates=1):
    lines = ["interface Get[T]:"]
    for i in range(members):
        lines.append(f"    function get{i}(self: Self) -> T")
    receivers = [("Box", "Int", "1")]
    if alternate:
        receivers.append(("Switch", "Bool", "true"))
    for name, result, _ in receivers:
        lines.extend([f"struct {name}:", f"    x: {result}",
                      f"impl Get[{result}] for {name}:" if declared else f"extend {name}:"])
        for i in range(members):
            lines.extend([f"    function get{i}(self: Self) -> {result}:", "        return self.x"])
    for i in range(templates):
        params = "T, S: Get[T]" if i % 2 else "S: Get[T], T"
        lines.extend([f"function value{i}[{params}](item: S) -> T:", "    return item.get0()"])
    lines.append("function probe():")
    for i, (name, _, literal) in enumerate(receivers):
        lines.append(f"    val v{i} = {name}({literal})")
    for i in range(calls):
        slot = i % len(receivers)
        name, result, _ = receivers[slot]
        template = i % templates
        arguments = f"{result}, {name}" if template % 2 else f"{name}, {result}"
        types = f"::[{arguments}]" if explicit else ""
        lines.append(f"    ignore value{template}{types}(v{slot})")
    instances = len({(i % templates, i % len(receivers)) for i in range(calls)})
    return "\n".join(lines) + "\n", 1 + members * len(receivers) + instances


def independent_bounds(bounds, members, calls):
    lines = []
    for i in range(bounds):
        lines.append(f"interface Read{i}[T]:")
        for j in range(members):
            lines.append(f"    function read{i}_{j}(self: Self) -> T")
    lines.extend(["struct Box:", "    x: Int", "extend Box:"])
    for i in range(bounds):
        for j in range(members):
            lines.extend([f"    function read{i}_{j}(self: Self) -> Int:", "        return self.x"])
    constraints = " & ".join(f"Read{i}[T{i}]" for i in range(bounds))
    types = ", ".join(f"T{i}" for i in range(bounds))
    lines.extend([f"function get[X: {constraints}, {types}](x: X) -> T0:", "    return x.read0_0()",
                  "function probe():", "    val box = Box(1)"])
    lines.extend(["    ignore get(box)"] * calls)
    return "\n".join(lines) + "\n", 2 + members * bounds


def live_product(width, branches):
    fields = ", ".join(["n"] * width)
    lines = ["function branch(n: Int) -> Int:", f"    val saved = ({fields})", "    var k = n"]
    for i in range(branches):
        lines.extend([f"    if k == {i}:", "        k += 1"])
    lines.extend(["    ignore saved", "    return k"])
    return "\n".join(lines) + "\n", 1


def partial_call(width, arity, calls):
    fields = ", ".join(["Int"] * width)
    parameters = ", ".join(f"n{i}: B" for i in range(arity))
    arguments = ", ".join(["1"] * arity)
    lines = [f"type Wide = ({fields})", f"function choose[A, B]({parameters}) -> B:",
             "    return n0", "function probe():"]
    lines.extend([f"    ignore choose::[Wide]({arguments})"] * calls)
    return "\n".join(lines) + "\n", 2


def pipeline(depth):
    body = ("from std import iter\nfunction increment(x: Int) -> Int:\n    return x + 1\n"
            "function probe() -> Int:\n    val source = range(4)" + " |> iter.map(it, increment)" * depth +
            "\n    return iter.fold(source, 0, (a, x) => a + x)\n")
    return body, 6 + 3 * depth


def pipeline_cache(compilers, source):
    """Report warm checks under the default budget and with room for all bodies."""
    for depth in range(1, 9):
        body, functions = pipeline(depth)
        source.write_text(body)
        for cli in compilers:
            for label, options in (("default", []), ("256MiB", ["--cache-bytes", str(256 * 1024**2)])):
                report = subprocess.check_output([cli, "check", "--session", *options, source],
                                                 text=True, input="\n:quit\n", timeout=60)
                rows = re.findall(r"^OK: (\d+) functions, (\d+) reused, (\d+) checked, (\d+) cache bytes$",
                                  report, re.MULTILINE)
                if len(rows) != 2 or any(int(row[0]) != functions for row in rows):
                    raise RuntimeError(report[:500])
                _, reused, checked, charged = rows[1]
                print(f"iter-map-{depth} {cli} {label} {reused} reused {checked} checked {charged} bytes",
                      flush=True)


def pipeline_rss(compilers, source, samples):
    """Measure peak RSS of two checks in one fresh session, including replay."""
    if sys.platform == "darwin":
        options, divisor = ["-l"], 1024**2
    elif sys.platform == "linux":
        options, divisor = ["-f", "%M maximum resident set size"], 1024
    else:
        raise RuntimeError("RSS measurement requires macOS time or GNU time on Linux")
    body, functions = pipeline(8)
    source.write_text(body)
    runs = {cli: [] for cli in compilers}
    for iteration in range(samples + 1):
        for cli in reversed(compilers) if iteration % 2 else compilers:
            result = subprocess.run(["/usr/bin/time", *options, cli, "check", "--session", source],
                                    capture_output=True, text=True, input="\n:quit\n", timeout=60,
                                    env=dict(os.environ, LC_ALL="C"), check=True)
            rows = re.findall(r"^OK: (\d+) functions, (\d+) reused, (\d+) checked,", result.stdout, re.MULTILINE)
            peak = re.search(r"(\d+)\s+maximum resident set size", result.stderr)
            if (not peak or len(rows) != 2 or any(int(r[0]) != functions for r in rows)
                    or int(rows[1][2]) != 0):
                raise RuntimeError((result.stdout[:500], result.stderr[:500]))
            if iteration:
                runs[cli].append(int(peak[1]) / divisor)
    for cli, values in runs.items():
        print(f"{cli} {len(values)} samples RSS MiB min={min(values):.2f} "
              f"median={statistics.median(values):.2f} max={max(values):.2f}")
        print(" ".join(f"{n:.2f}" for n in values))


def compare(compilers, source, functions):
    samples = {cli: [] for cli in compilers}
    for iteration in range(8):
        for cli in reversed(compilers) if iteration % 2 else compilers:
            start = time.perf_counter_ns()
            report = subprocess.check_output([cli, "check", source], text=True, timeout=60)
            elapsed = time.perf_counter_ns() - start
            if not report.startswith(f"OK: {functions} functions"):
                raise RuntimeError(report)
            if iteration:
                samples[cli].append(elapsed / 1e6)
    return {cli: statistics.median(values) for cli, values in samples.items()}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compilers", nargs="+", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--pipeline-rss", type=int, metavar="SAMPLES", help="measure peak RSS on 8 maps")
    mode.add_argument("--pipeline-cache", action="store_true", help="measure session reuse by iterator depth")
    args = parser.parse_args()
    tools = [path.resolve() for path in args.compilers]
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "main.lsyn"
        if args.pipeline_rss is not None:
            if args.pipeline_rss < 1:
                parser.error("--pipeline-rss needs a positive sample count")
            pipeline_rss(tools, source, args.pipeline_rss)
            raise SystemExit(0)
        if args.pipeline_cache:
            pipeline_cache(tools, source)
            raise SystemExit(0)
        for label, (body, count) in [
            ("partial-call", partial_call(2048, 24, 16)),
            *((f"iter-map-{depth}", pipeline(depth)) for depth in (1, 3, 5)),
            ("live-product", live_product(128, 100)),
            ("single-method", example(1, 2000)),
            ("single-call", example(100, 1)),
            ("declared", example(100, 2000, declared=True)),
            ("structural-explicit", example(100, 2000, explicit=True)),
            ("structural-inferred", example(100, 2000)),
            ("alternating", example(100, 2000, alternate=True)),
            ("independent-bounds", independent_bounds(10, 10, 2000)),
            ("templates-explicit", example(100, 2000, templates=16, explicit=True)),
            ("templates-inferred", example(100, 2000, templates=16)),
            ("templates-alternating", example(100, 2000, templates=15, alternate=True)),
        ]:
            source.write_text(body)
            for compiler, milliseconds in compare(tools, source, count).items():
                print(label, compiler, f"{milliseconds:.2f} ms", flush=True)
    root = Path(__file__).resolve().parents[1]
    for example_path in ("compiler/tests/fixtures/lazy_iter.lsyn", "examples/working/row_totals.lsyn"):
        source = root / example_path
        reference = subprocess.check_output([tools[0], "check", source], text=True, timeout=60)
        count = int(reference.split()[1])
        for compiler, milliseconds in compare(tools, source, count).items():
            print(source.stem, compiler, f"{milliseconds:.2f} ms", flush=True)
