"""Measure checked inout writeback, including row reconstruction and validation."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import tempfile
import time


PAYLOADS = {
    "text": ("name: Text", '"syntrel"', 'name == "syntrel"'),
    "int": ("amount: Int", "18446744073709551617", "amount == 18446744073709551617"),
    "list": ("labels: List[Text]", '["a", "b"]', 'labels[1] == "b"'),
}


def wide_program(n, iterations, case, extras):
    # Alternate two complete records. Both directions rotate the same
    # references or replace every reference with an unrelated handle.
    lines = ["struct Row:"]
    lines += [f"    field{i}: Text" for i in range(n)]
    lines += [f"    {field}" for field, _, _ in extras]
    lines += ["", "@entry", "function main():"]
    count = n if case == "rotate" else 2 * n
    lines += [f'    val text{i} = "item{i}"' for i in range(count)]
    for i, (_, initial, _) in enumerate(extras):
        lines.append(f"    val extra{i} = {initial}")
    original = list(range(n))
    changed = original[1:] + original[:1] if case == "rotate" else list(range(n, 2 * n))

    def row(order):
        args = [f"text{i}" for i in order] + [f"extra{i}" for i in range(len(extras))]
        return "Row(" + ", ".join(args) + ")"

    lines += [f"    val first = {row(original)}", f"    val second = {row(changed)}",
              "    var rows = [first]", "    val choices = [second, first]",
              "    var next: UInt[64] = 0", f"    for step in range({iterations}):",
              "        rows[0] = choices[next]", "        next = 1 - next"]
    expected = changed if iterations % 2 else original
    lines += [f'    assert rows[0].field{i} == "item{value}"' for i, value in enumerate(expected)]
    lines += [f"    assert rows[0].{test}" for _, _, test in extras]
    return "\n".join(lines) + "\n"


def program(n, iterations, case="checked", payload="plain"):
    extras = []
    if payload == "mixed":
        extras = list(PAYLOADS.values())
    elif payload != "plain":
        extras = [PAYLOADS[payload]]
    if case in ("rotate", "replace"):
        return wide_program(n, iterations, case, extras)
    fields = range(n)
    lines = ["struct Row:"]
    lines += [f"    var f{i}: UInt[64]" for i in fields]
    lines += [f"    {field}" for field, _, _ in extras]
    if case == "swap":
        lines += ["    var left: Text", "    var right: Text"]
    # Retain joint writeback in the control. LLVM folds the reflexive
    # comparison, whereas removing the invariant changes the lowering.
    lines += ["    invariant f0 <= f0" if case == "control" else "    invariant f0 <= f1", ""]
    params = ", ".join(f"inout v{i}: UInt[64]" for i in fields)
    if case == "swap":
        params += ", inout left: Text, inout right: Text"
    lines.append(f"function bump({params}):")
    lines += [f"    v{i} += 1" for i in fields]
    values = ", ".join(str(i * iterations) for i in fields)
    for _, initial, _ in extras:
        values += ", " + initial
    if case == "swap":
        lines += ["    val saved = left", "    left = right", "    right = saved"]
        values += ', "red", "blue"'
    rows = ", ".join(["initial"] * n)
    args = ", ".join(f"inout rows[indices[{i}]].f{i}" for i in fields)
    if case == "swap":
        # One distinct row permutes two handles. With multiple rows, each
        # of the first two changes one handle and keeps its other fields.
        args += ", inout rows[indices[0]].left, inout rows[indices[1]].right"
    lines += ["", "@entry", "function main(args: List[Text]):",
              f"    val initial = Row({values})", f"    var rows = [{rows}]",
              f"    var indices: List[UInt[64]] = [{', '.join(map(str, fields))}]",
              "    var i: UInt[64] = 0", f"    while i < {n}:", "        indices[i] = i % args.length()", "        i += 1",
              f"    for step in range({iterations}):"]
    if case in ("scalar", "snapshot"):
        lines.append("        val before = rows" if case == "snapshot" else "        val before = rows[0].f0")
    lines.append(f"        bump({args})")
    if case in ("scalar", "snapshot"):
        old = "before[0].f0" if case == "snapshot" else "before"
        lines.append(f"        assert {old} + 1 == rows[0].f0")
    lines += [f"    assert rows[indices[{i}]].f{i} == {(i + 1) * iterations}" for i in fields]
    if case == "swap":
        left, right = ("blue", "red") if iterations % 2 else ("red", "blue")
        lines += [f'    assert rows[indices[0]].left == "{left}"',
                  f'    assert rows[indices[1]].right == "{right}"',
                  '    if indices[0] != indices[1]:',
                  '        assert rows[indices[0]].right == "blue" and rows[indices[1]].left == "red"']
    if extras:
        lines.append(f"    for item in range({n}):")
        lines += [f"        assert rows[item].{test}" for _, _, test in extras]
    return "\n".join(lines) + "\n"


def measure(options, root, n):
    src = root / "probe.lsyn"
    src.write_text(program(n, options.iterations, options.case, options.payload))
    commands = {}
    sizes = {}
    for name, cli in (("current", options.cli), ("baseline", options.baseline)):
        if cli is None:
            continue
        if options.mode == "start":
            commands[name] = [cli.resolve(), "start", src]
        else:
            app = root / name
            flags = ["--data-cost"] if options.mode == "cost" else []
            subprocess.run([cli.resolve(), "build", "-O2", *flags, src, app], check=True)
            sizes[name] = app.stat().st_size
            commands[name] = [app]
    wide = options.case in ("rotate", "replace")
    for distinct in ([1] if wide else sorted({1, n // 2, n})):
        args = [] if wide else ["x"] * distinct
        if options.mode == "cost":
            # Keep instrumented runs out of the timing samples.
            reports = {name: subprocess.run(cmd + args, check=True, stderr=subprocess.PIPE,
                                            text=True).stderr for name, cmd in commands.items()}
            report = reports["current"]
            if "index update" not in report or reports.get("baseline", report) != report:
                raise RuntimeError(f"missing or divergent cost reports for {n} fields, {distinct} rows: {reports}")
            print(f"{options.payload}, {options.case}, {n} fields, {distinct} rows", flush=True)
            print(report, end="", flush=True)
            continue
        samples = {name: [] for name in commands}
        for trial in range(options.repeats + 1):
            # Warm both paths once, then alternate to limit ordering bias.
            for name in reversed(commands) if trial % 2 else commands:
                command = commands[name] + args
                start = time.perf_counter_ns()
                subprocess.run(command, check=True)
                elapsed = time.perf_counter_ns() - start
                if trial:
                    samples[name].append(elapsed)
        medians = {k: statistics.median(v) for k, v in samples.items()}
        result = dict(payload=options.payload, case=options.case, fields=n, rows=distinct, iterations=options.iterations, mode=options.mode,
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
    parser.add_argument("--mode", choices=["start", "aot", "cost"], default="aot",
                        help="time start or a compiled program, or compare AOT data-cost reports")
    parser.add_argument("--payload", choices=["plain", *PAYLOADS, "mixed"], default="plain",
                        help="additional unchanged fields kept in every row")
    parser.add_argument("--case", choices=["checked", "control", "scalar", "snapshot", "swap", "rotate", "replace"], default="checked",
                        help="rotate or replace all text fields, swap two, or measure numeric updates")
    parser.add_argument("--fields", type=int, nargs="+", default=[4, 8, 16])
    parser.add_argument("--iterations", type=int)
    parser.add_argument("--repeats", type=int, default=5)
    options = parser.parse_args()
    if options.iterations is None:
        options.iterations = {"start": 30, "aot": 150000, "cost": 10}[options.mode]
    if min(options.fields) < 2 or min(options.iterations, options.repeats) < 1:
        parser.error("need at least two fields and positive iterations and repeats")
    with tempfile.TemporaryDirectory() as work:
        for count in options.fields:
            measure(options, Path(work), count)
