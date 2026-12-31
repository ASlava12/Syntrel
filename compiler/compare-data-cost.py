"""Record and compare self-contained, deterministic Syntrel AOT or JIT workloads."""
import argparse
from collections import Counter, defaultdict
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import tempfile
import time

LOGICAL = ("list_work", "peak_list", "peak_blob", "peak_int")
PHYSICAL = ("slot_buffers", "reserved", "slots_copied", "payload_copied", "shared")
COUNTERS = ("calls", "logical_bytes", *PHYSICAL)
IDENTITY = ("workload", "stdin", "stdout", "target", "mode")
MAX = (1 << 64) - 1


def require(condition, message="invalid or incomplete profile"):
    if not condition:
        raise ValueError(message)


def parse(report, engine):
    lines = report.decode("ascii").splitlines()
    require(len(lines) >= 2 and lines[-1] == f"complete {len(lines)-2}",
            "incomplete run or unsupported data-cost runtime")
    header = lines[0].split()
    require(len(header) == 5 and header[0] == "sites-v1")
    sites = []
    for line in lines[1:-1]:
        fields = line.split(" ")
        require(len(fields) == 5 + len(COUNTERS))
        path, op, mode = (bytes.fromhex(fields[i]).decode() for i in (0, 3, 4))
        sites.append(dict(path=path, line=int(fields[1]), column=int(fields[2]),
                          operation=op, mode=mode, **dict(zip(COUNTERS, map(int, fields[5:])))))
    return dict(schema=f"syntrel-{engine}-1", sites=sites, count=len(sites),
                **dict(zip(LOGICAL, map(int, header[1:]))))


def validate(profile):
    require(isinstance(profile, dict))
    require(all(isinstance(profile.get(k), str) and profile[k] for k in IDENTITY))
    engine = profile["mode"].partition(" ")[0]
    require(engine in ("aot", "jit") and profile.get("schema") == f"syntrel-{engine}-1",
            "incompatible profiles: mode or schema")
    require(isinstance(profile.get("fixtures"), list) and
            all(isinstance(value, str) and len(value) == 64 for value in profile["fixtures"]))
    sites = profile.get("sites")
    require(isinstance(sites, list) and type(profile.get("count")) is int and profile["count"] == len(sites))
    for row in sites:
        require(isinstance(row, dict) and all(isinstance(row.get(k), str)
                                             for k in ("path", "operation", "mode")))
        if "source_line" in row:
            require(isinstance(row["source_line"], str) and re.fullmatch("[0-9a-f]{64}", row["source_line"]),
                    "invalid source line fingerprint")
        require(all(type(row.get(k)) is int and 0 <= row[k] < MAX
                    for k in ("line", "column", *COUNTERS)), "invalid or saturated site")
    require(all(type(profile.get(k)) is int and 0 <= profile[k] < MAX
                for k in (*LOGICAL, "process_ns")))
    require(sum(s["logical_bytes"] for s in sites if s["mode"] != "output") == profile["list_work"],
            "unaccounted list work")
    return profile


def fingerprint_lines(sites, source, started):
    """Only inspect local regular source files while recording, never during diff."""
    root = source.resolve()
    if root.is_file():
        root = root.parent
    files = defaultdict(list)
    for row in sites:
        if row["line"] and row["path"].endswith(".lsyn"):
            files[row["path"]].append(row)
    for name, rows in files.items():
        try:
            path = Path(name).resolve(strict=True)
            if root not in path.parents or not path.is_file():
                continue
            stat = path.stat()
            if stat.st_mtime_ns > started:
                continue
            lines = path.read_bytes().replace(b"\r\n", b"\n").split(b"\n")
            if stat.st_mtime_ns != path.stat().st_mtime_ns:
                continue
        except (OSError, RuntimeError):
            continue
        # Count even unexecuted lines so different branches cannot masquerade
        # as one moved site. Store only digests for measured unique lines.
        measured = {lines[r["line"] - 1] for r in rows if r["line"] <= len(lines)}
        counts = Counter(line for line in lines if line in measured)
        digests = {}
        for row in rows:
            number = row["line"]
            if number > len(lines):
                continue
            line = lines[number - 1]
            if line and counts[line] == 1:
                if number not in digests:
                    digests[number] = hashlib.sha256(line).hexdigest()
                row["source_line"] = digests[number]


def record(args):
    data = args.input.read_bytes() if args.input else b""
    fixtures = [hashlib.sha256(path.read_bytes()).hexdigest() for path in args.fixture]
    flags = ["-" + args.level, "--data-cost"]
    if args.optimize_data:
        flags.append("--optimize-data")
    started = time.time_ns()
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / ("run.exe" if os.name == "nt" else "run")
        if args.engine == "aot":
            subprocess.run([args.compiler, "build", *flags, args.source, binary], check=True)
            command = [binary]
        else:
            command = [args.compiler, "start-jit", *flags, args.source]
        env = dict(os.environ, SYNTREL_DATA_COST_FORMAT="sites-v1")
        start = time.perf_counter_ns()
        run = subprocess.run(command, env=env, input=data, capture_output=True)
        elapsed = time.perf_counter_ns() - start
        require(fixtures == [hashlib.sha256(path.read_bytes()).hexdigest() for path in args.fixture],
                "input fixtures changed during run")
        if run.returncode:
            # Both launchers print the partial frame before the diagnostic.
            end = re.search(rb"^(?:partial|complete) [0-9]+\r?\n", run.stderr, re.MULTILINE)
            if end and run.stderr.startswith(b"sites-v1 "):
                sys.stderr.buffer.write(run.stderr[end.end():])
            else:
                sys.stderr.buffer.write(run.stderr)
            raise ValueError(f"failed run (exit {run.returncode}), profile discarded")
        profile = parse(run.stderr, args.engine)
    profile.update(workload=args.workload, stdin=hashlib.sha256(data).hexdigest(),
                   stdout=hashlib.sha256(run.stdout).hexdigest(), process_ns=elapsed,
                   target=f"{platform.system()}-{platform.machine()}-{sys.maxsize.bit_length()+1}",
                   mode=" ".join([args.engine, *flags]))
    fingerprint_lines(profile["sites"], args.source, started)
    profile["fixtures"] = fixtures
    encoded = json.dumps(validate(profile), ensure_ascii=False, indent=2)
    with args.output.open("x", encoding="utf-8") as out:
        print(encoded, file=out)


def aggregate(profile):
    totals = {k: profile[k] for k in LOGICAL}
    sites = {}
    anchors = {}
    for row in profile["sites"]:
        # Multiple standard library sites can be charged to one source expression.
        key = tuple(row[k] for k in ("path", "line", "column", "operation", "mode"))
        digest = row.get("source_line")
        require(anchors.setdefault(key, digest) == digest, "inconsistent source line fingerprint")
        current = sites.setdefault(key, dict.fromkeys(COUNTERS, 0))
        for k in COUNTERS:
            current[k] += row[k]
    for k in PHYSICAL:
        totals[k] = sum(row[k] for row in sites.values())
    unique = {}
    for key, digest in anchors.items():
        if digest:
            path, line, col, operation, mode = key
            anchor = (path, digest, col, operation, mode)
            require(anchor not in unique, "ambiguous source line fingerprint")
            unique[anchor] = key
    return totals, sites, unique


def align(left, right, old_lines, new_lines):
    # Reserve both ends of all moves before matching coordinates. A swap or
    # a new operation at the old address must not reuse either endpoint.
    moved = {new_lines[k]: old_lines[k] for k in old_lines.keys() & new_lines.keys()
             if old_lines[k] != new_lines[k]}
    used = set(moved.values())
    for key in sorted(right):
        previous = moved.get(key, key if key in left and key not in used else None)
        if previous is not None:
            used.add(previous)
        yield previous, key
    for key in sorted(left.keys() - used):
        yield key, None


def compare(args):
    before, after = (validate(json.loads(p.read_text(encoding="utf-8"))) for p in (args.before, args.after))
    mismatch = [k for k in (*IDENTITY, "fixtures") if before[k] != after[k]]
    require(not mismatch, "incompatible profiles: " + ", ".join(mismatch))
    old, left, old_lines = aggregate(before)
    new, right, new_lines = aggregate(after)
    for k in old:
        print(f"{k}: {old[k]} -> {new[k]} ({new[k]-old[k]:+d})")
    includes = "compilation and reporting" if before["mode"].startswith("jit ") else "reporting"
    print(f"process_ns (includes {includes}): {before['process_ns']} -> {after['process_ns']}")
    for previous, current in align(left, right, old_lines, new_lines):
        path, line, col, op, mode = current or previous
        diff = {k: right.get(current, {}).get(k, 0) - left.get(previous, {}).get(k, 0) for k in COUNTERS}
        if any(diff.values()):
            location = f"{path}:{line}:{col}"
            if previous and current and previous != current:
                location += f" (was {previous[1]}:{previous[2]})"
            print(f"{location} {op} ({mode})", *(f"{k} {v:+d}" for k, v in diff.items() if v))
    return int(args.fail_on_copy and any(new[k] > old[k] for k in ("slots_copied", "payload_copied")))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    save = commands.add_parser("record")
    save.add_argument("source", type=Path)
    save.add_argument("output", type=Path)
    save.add_argument("--workload", required=True, help="stable identity of workload and external fixtures")
    save.add_argument("--input", type=Path, help="stdin bytes (default empty)")
    save.add_argument("--fixture", type=Path, action="append", default=[],
                      help="hash an external input file, repeat in stable order")
    save.add_argument("--compiler", default="syntrel")
    save.add_argument("--engine", choices=["aot", "jit"], default="aot",
                      help="AOT by default. JIT time includes compilation. Compare only matching modes.")
    save.add_argument("--level", choices=["O0", "O2"], default="O2")
    save.add_argument("--optimize-data", action="store_true")
    save.set_defaults(action=record)
    diff = commands.add_parser(
        "diff", description="Match unique unchanged lines within a file even when line numbers shift.")
    diff.add_argument("before", type=Path)
    diff.add_argument("after", type=Path)
    diff.add_argument("--fail-on-copy", action="store_true",
                      help="exit 1 if either copied-byte counter increases (list slots or payload)")
    diff.set_defaults(action=compare)
    args = parser.parse_args()
    try:
        return args.action(args)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    sys.exit(main())
