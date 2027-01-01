"""Measure checked inout writeback, including row reconstruction and validation."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import tempfile
import time


def program(n, iterations):
    fields = range(n)
    lines = ["struct Row:"]
    lines += [f"    var f{i}: UInt[64]" for i in fields]
    lines += ["    invariant f0 <= f1", ""]
    params = ", ".join(f"inout v{i}: UInt[64]" for i in fields)
    lines.append(f"function bump({params}):")
    lines += [f"    v{i} += 1" for i in fields]
    values = ", ".join(str(i * iterations) for i in fields)
    rows = ", ".join(["initial"] * n)
    args = ", ".join(f"inout rows[indices[{i}]].f{i}" for i in fields)
    lines += ["", "@entry", "function main(args: List[Text]):",
              f"    val initial = Row({values})", f"    var rows = [{rows}]",
              f"    var indices: List[UInt[64]] = [{', '.join(map(str, fields))}]",
              "    var i: UInt[64] = 0", f"    while i < {n}:", "        indices[i] = i % args.length()", "        i += 1",
              f"    for step in range({iterations}):", f"        bump({args})"]
    lines += [f"    assert rows[indices[{i}]].f{i} == {(i + 1) * iterations}" for i in fields]
    return "\n".join(lines) + "\n"


def measure(options, root, n):
    src = root / "probe.lsyn"
    src.write_text(program(n, options.iterations))
    commands = {}
    sizes = {}
    for name, cli in (("current", options.cli), ("baseline", options.baseline)):
        if cli is None:
            continue
        if options.mode == "start":
            commands[name] = [cli.resolve(), "start", src]
        else:
            app = root / name
            subprocess.run([cli.resolve(), "build", "-O2", src, app], check=True)
            sizes[name] = app.stat().st_size
            commands[name] = [app]
    for distinct in sorted({1, n // 2, n}):
        samples = {name: [] for name in commands}
        for trial in range(options.repeats + 1):
            # Warm both paths once, then alternate to limit ordering bias.
            for name in reversed(commands) if trial % 2 else commands:
                command = commands[name] + ["x"] * distinct
                start = time.perf_counter_ns()
                subprocess.run(command, check=True)
                elapsed = time.perf_counter_ns() - start
                if trial:
                    samples[name].append(elapsed)
        medians = {k: statistics.median(v) for k, v in samples.items()}
        result = dict(fields=n, rows=distinct, iterations=options.iterations, mode=options.mode,
                      median_ms={k: round(v / 1e6, 3) for k, v in medians.items()})
        if sizes:
            result["executable_bytes"] = sizes
        if options.baseline:
            result["time_change_pct"] = round(100 * (medians["current"] / medians["baseline"] - 1), 2)
        print(json.dumps(result), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--baseline", type=Path, help="another syntrel compiler for paired runs")
    parser.add_argument("--mode", choices=["start", "aot"], default="aot")
    parser.add_argument("--fields", type=int, nargs="+", default=[4, 8, 16])
    parser.add_argument("--iterations", type=int)
    parser.add_argument("--repeats", type=int, default=5)
    options = parser.parse_args()
    if options.iterations is None:
        options.iterations = 30 if options.mode == "start" else 150000
    if min(options.fields) < 2 or min(options.iterations, options.repeats) < 1:
        parser.error("need at least two fields and positive iterations and repeats")
    with tempfile.TemporaryDirectory() as work:
        for count in options.fields:
            measure(options, Path(work), count)
