"""Measure repeated type checking of tables with inferred callback effects."""
import argparse
from functools import partial
import json
from pathlib import Path
import runpy
import statistics
import subprocess
import tempfile
import time

CHECK = runpy.run_path(str(Path(__file__).with_name("benchmark-session.py")))["CHECK"]


def measure(cli, source, repeats, count, *, cold=False, closures=0):
    limits = ["--cache-bytes", "0"] if cold else []
    start = time.monotonic()
    proc = subprocess.run([cli, "check", "--session", *limits, source], input="\n" * repeats + ":quit\n",
                          capture_output=True, text=True, timeout=120, check=True)
    elapsed = time.monotonic() - start
    rows = [tuple(map(int, row.groups())) for row in CHECK.finditer(proc.stdout)]
    row = check_rows(cli, rows, repeats, count, proc.stderr, closures=closures)
    if cold and row != (count + closures, 0, count, 0):
        raise RuntimeError(f"Unexpected cache reuse with disabled cache: {row}")
    return elapsed, row


def check_rows(cli, rows, repeats, count, stderr="", *, closures=0):
    # A lifted closure is a MIR function cached with its enclosing definition.
    functions = count + closures
    if (len(rows) != repeats + 1 or rows[0][:3] != (functions, 0, count)
            or len(set(rows[1:])) != 1 or rows[-1][0] != functions or sum(rows[-1][1:3]) != count):
        raise RuntimeError(f"Unexpected session results for {cli}: {rows[:3]} {stderr[:500]}")
    return rows[-1]


def cycle_sources(count, fields, variants, factories):
    handlers = count - 1
    bodies = ["struct Box[T]:\n    value: T\n"] if fields else []
    if variants:
        bodies.append("enum Route[T]:\n    Empty\n    Ready(handler: T)\n")
    if factories:
        bodies.append("function relay[T](item: T) -> T:\n    return item\n"
                      "function pair[T](item: T) -> (Int, T):\n")
        if factories == "captures":
            bodies.append("    val make: () -> T effects [] = () => relay(item)\n    return (0, make())\n")
        elif factories == "indirect":
            bodies.append("    val make = relay::[T]\n    return (0, make(item))\n")
        else:
            bodies.append("    return (0, relay(item))\n")
    for i in range(handlers):
        name = f"handler{(i + 1) % handlers}"
        bodies.append(f"function handler{i}(n: Int) -> Int:\n")
        if not i:
            bodies.append("    if n == 0:\n        return leaf(n)\n")
        if factories:
            bodies.append(f"    val next = pair({name})[1]\n    return next(n - 1)\n")
        elif variants:
            bodies.append(f"    val item = Route.Ready({name})\n"
                          "    match Array(item, item).get(0):\n"
                          "        case Some(route):\n"
                          "            match route:\n"
                          "                case Route.Ready(f):\n"
                          "                    return f(n - 1)\n"
                          "                case Route.Empty:\n"
                          "                    return n\n"
                          "        case None:\n"
                          "            return n\n")
        elif fields:
            bodies.append(f"    val pair = Box((n, {name}))\n"
                          "    val rows = Array(pair, pair)\n"
                          "    val next = rows[0].value[1]\n"
                          "    return next(n - 1)\n")
        else:
            bodies.append(f"    val calls = Array({name}, {name})\n    return calls[0](n - 1)\n")
    return [f"function leaf(n: Int) -> Int:\n    return Shared(n + {n}).get()\n" +
            "".join(bodies) for n in (1, 2)]


def measure_cold_cycle(cli, source, repeats, count, *, fields=False, variants=False, factories=False):
    source.write_text(cycle_sources(count, fields, variants, factories)[0])
    return measure(cli, source, repeats, count + (2 if factories else 0), cold=True,
                   closures=int(factories == "captures"))


def measure_cycle(cli, source, repeats, count, *, fields=False, variants=False, factories=False):
    versions = cycle_sources(count, fields, variants, factories)
    source.write_text(versions[0])
    rows = []
    start = time.monotonic()
    with subprocess.Popen([cli, "check", "--session", source], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True) as proc:
        for i in range(repeats + 1):
            if i:
                source.write_text(versions[i % 2])
            proc.stdin.write(("\n" if i else "") + ":resources\n")
            proc.stdin.flush()
            for line in proc.stdout:
                if line.startswith("{"):
                    status = json.loads(line)
                    if not status["ok"] or status["requests"] != i + 1:
                        raise RuntimeError(f"Unexpected session status: {status}")
                    break
                match = CHECK.fullmatch(line.strip())
                if match:
                    rows.append(tuple(map(int, match.groups())))
            else:
                raise RuntimeError(f"{cli} stopped at edit {i}")
        proc.stdin.write(":quit\n")
        proc.stdin.flush()
        if proc.wait(timeout=10):
            raise RuntimeError(f"{cli} failed to finish the session")
    elapsed = time.monotonic() - start
    return elapsed, check_rows(cli, rows, repeats, count + (2 if factories else 0),
                               closures=int(factories == "captures"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--baseline")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--cycle-edits", action="store_true",
                      help="edit a leaf called by a recursive ring of handlers")
    mode.add_argument("--cold-cycle", action="store_true",
                      help="check the recursive ring repeatedly with the session cache disabled")
    shape = parser.add_mutually_exclusive_group()
    shape.add_argument("--captures", dest="factories", action="store_const", const="captures",
                       help="extract callbacks returned through a captured generic value")
    shape.add_argument("--indirect", dest="factories", action="store_const", const="indirect",
                       help="extract callbacks returned through an indirect generic call")
    shape.add_argument("--factories", action="store_const", const="direct",
                       help="extract callbacks returned by nested generic functions")
    shape.add_argument("--variants", action="store_true",
                       help="unwrap each recursive callback through Option and a generic enum")
    shape.add_argument("--fields", action="store_true",
                        help="read each recursive callback from a tuple in a generic struct")
    parser.add_argument("--handlers", type=int, default=100)
    parser.add_argument("--repeats", type=int, default=100)
    parser.add_argument("--rounds", type=int, default=4)
    args = parser.parse_args()
    if min(args.handlers, args.repeats, args.rounds) < 1:
        parser.error("handlers, repeats and rounds must be positive")
    run = measure
    if args.cycle_edits or args.cold_cycle:
        run = partial(measure_cycle if args.cycle_edits else measure_cold_cycle, fields=args.fields,
                      variants=args.variants, factories=args.factories)
    elif args.fields or args.variants or args.factories:
        parser.error("--fields, --variants, --captures, --indirect or --factories requires --cycle-edits or --cold-cycle")
    commands = {"current": args.cli}
    if args.baseline:
        commands = {"baseline": args.baseline, **commands}
    samples = {key: [] for key in commands}
    observations = {}
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "tables.lsyn"
        if run is measure:
            source.write_text("function leaf(n: Int) -> Int:\n    return Shared(n).get()\n" + "".join(
                f"function handler{i}(n: Int) -> Int:\n    val calls = Array(leaf, leaf)\n    return calls[0](n)\n"
                for i in range(args.handlers)))
        for cli in commands.values():
            run(cli, source, 3, args.handlers + 1)
        for i in range(args.rounds):
            for key in (reversed(commands) if i % 2 else commands):
                elapsed, row = run(commands[key], source, args.repeats, args.handlers + 1)
                if observations.setdefault(key, row) != row:
                    raise RuntimeError(f"Inconsistent cache statistics for {key}")
                samples[key].append(elapsed)
    report = {"handlers": args.handlers, "repeats": args.repeats, "rounds": args.rounds}
    if args.cycle_edits:
        report["cycle_edits"] = True
    if args.cold_cycle:
        report["cold_cycle"] = True
    if args.fields:
        report["fields"] = True
    if args.variants:
        report["variants"] = True
    if args.factories:
        report["factories" if args.factories == "direct" else args.factories] = True
    for key, times in samples.items():
        _, reused, checked, cache_bytes = observations[key]
        report[key] = dict(reused=reused, checked=checked, cache_bytes=cache_bytes,
                           seconds=times, median_seconds=statistics.median(times))
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
