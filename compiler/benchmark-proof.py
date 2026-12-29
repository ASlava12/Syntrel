"""Measure standalone check/prove and persistent check/prove sessions after single-field edits."""
import argparse
import csv
from contextlib import ExitStack
import json
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import sys
import tempfile
import time

EXAMPLES = Path(__file__).resolve().parents[1] / "examples"
CASES = (
    ("Wire", "edge/http/http2/frame.lsyn", "size: UInt[24]", "@little_endian\n    size: UInt[24]"),
    ("Packet", "edge/src/coap.lsyn", "@until(0xff)", "@until(0xfe)"),
    ("Envelope", "protocol/header_nested.lsyn", "total: UInt[16]", "@little_endian\n    total: UInt[16]"),
)


def snapshot(root):
    return {p.relative_to(root): (s.st_ino, s.st_size, s.st_mtime_ns, s.st_mode)
            for p in root.rglob("*") for s in [p.lstat()]}


def measure(helper, command, root, env):
    proc = subprocess.run([helper, *command], cwd=root, env=env, stdin=subprocess.DEVNULL,
                          capture_output=True, timeout=60)
    if proc.returncode:
        raise RuntimeError((command, proc.stderr))
    ns, peak, writes = map(int, proc.stderr.split())
    return proc.stdout, dict(ms=ns / 1e6, peak_bytes=peak, os_write_bytes=writes)


def session_check(proc, first=False, proof=False):
    start = time.perf_counter_ns()
    proc.stdin.write(b":resources\n" if first else b"\n:resources\n")
    proc.stdin.flush()
    summary = proc.stdout.readline()
    if proof:
        if not summary.startswith(b"PROVED:"):
            raise RuntimeError(summary)
        proof_output = summary
        summary = proc.stdout.readline()
    prefix = b"" if proof else rb"OK: \d+ functions, "
    match = re.fullmatch(prefix + rb"(\d+) reused, (\d+) checked, (\d+) cache bytes\n", summary)
    if not match:
        raise RuntimeError(summary)
    reused, checked, cache = map(int, match.groups())
    for line in proc.stdout:
        if line.startswith(b"{"):
            elapsed = time.perf_counter_ns() - start
            stats = json.loads(line)
            if not stats["ok"] or stats["semantic_bytes"] != cache or stats["object_bytes"]:
                raise RuntimeError(stats)
            sample = dict(ms=elapsed / 1e6, rss_bytes=stats["rss_bytes"], peak_bytes=stats["peak_rss_bytes"],
                        os_write_bytes=stats["os_write_bytes"], reused=reused, checked=checked, cache_bytes=cache)
            if proof:
                sample["output"] = proof_output
            return sample
    raise RuntimeError("session ended without resource report")


def schedule(source, versions, repeat):
    # Every transition is paired with an unchanged run on identical bytes.
    for i in range(repeat + 1):
        for version in (1, 0):
            source.write_bytes(versions[version])
            for edit in (True, False):
                before = snapshot(source.parent)
                yield i, version, edit
                if before != snapshot(source.parent) or source.read_bytes() != versions[version]:
                    raise RuntimeError("compiler modified the isolated tree")


def setup(root, name, path, old, new):
    root.mkdir()
    temp = root / "tmp"
    temp.mkdir()
    env = dict(os.environ, HOME=str(root), TMPDIR=str(temp), TMP=str(temp), TEMP=str(temp),
               XDG_CACHE_HOME=str(temp))
    if name == "Packet":
        for module in (EXAMPLES / "edge/http/websocket").glob("*.lsyn"):
            (root / module.name).write_bytes(module.read_bytes())
    original = (EXAMPLES / path).read_text()
    if original.count(old) != 1:
        raise ValueError(f"ambiguous edit in {path}")
    versions = [original.encode(), original.replace(old, new).encode()]
    source = root / Path(path).name
    source.write_bytes(versions[0])
    return env, source, versions


def compare(cli, reference, helper, root, repeat, case, writer):
    name = case[0]
    env, source, versions = setup(root, *case)
    for cycle, version, edit in schedule(source, versions, repeat):
        pair = [("before", reference), ("after", cli)]
        if (cycle + version + edit) % 2:
            pair.reverse()
        outputs = []
        for tag, tool in pair:
            output, sample = measure(helper, [tool, "prove", source, name], root, env)
            if not output.startswith(f"PROVED: BinaryHeader {name} (".encode()):
                raise RuntimeError(output)
            outputs.append(output)
            if cycle:
                writer.writerow([name, cycle, version, edit, tag, sample["ms"],
                                 sample["peak_bytes"], sample["os_write_bytes"]])
        if outputs[0] != outputs[1]:
            raise RuntimeError((name, outputs))


def compare_session(cli, reference, root, repeat, case, writer, proof=False, disable_reference=False):
    name = case[0]
    env, source, versions = setup(root, *case)
    budgets = [(8, [])] if proof else [(8, []), (32, ["--cache-bytes", "33554432"])]
    for mib, options in budgets:
        with ExitStack() as stack:
            sessions = {}
            previous = {}
            for tag, tool in (("before", reference), ("after", cli)):
                args = [tool, "check", "--session", *options, source]
                if proof:
                    limit = ["--cache-bytes", "0"] if disable_reference and tag == "before" else []
                    args = [tool, "prove", "--session", *limit, source, name]
                proc = stack.enter_context(subprocess.Popen(
                    args, cwd=root, env=env,
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE))
                sessions[tag] = proc
                previous[tag] = session_check(proc, first=True, proof=proof)
            for cycle, version, edit in schedule(source, versions, repeat):
                tags = ["before", "after"]
                if (cycle + version + edit) % 2:
                    tags.reverse()
                for tag in tags:
                    sample = session_check(sessions[tag], proof=proof)
                    writes = sample["os_write_bytes"]
                    if writes is None or previous[tag]["os_write_bytes"] is None:
                        raise RuntimeError("session write counter unavailable")
                    limit = 0 if disable_reference and tag == "before" else mib
                    if sample["cache_bytes"] > limit * 2**20:
                        raise RuntimeError("cache budget exceeded")
                    if cycle:
                        writer.writerow([name, limit, cycle, version, edit, tag, sample["ms"],
                                         sample["peak_bytes"], writes - previous[tag]["os_write_bytes"],
                                         sample["cache_bytes"], sample["reused"], sample["checked"]])
                    previous[tag] = sample
                if proof and previous["before"]["output"] != previous["after"]["output"]:
                    raise RuntimeError("different proof results")
                if len({s["checked"] + s["reused"] for s in previous.values()}) != 1:
                    raise RuntimeError("different numbers of functions")
            for proc in sessions.values():
                proc.stdin.write(b":quit\n")
                proc.stdin.flush()
                if proc.wait(timeout=10):
                    raise RuntimeError("session failed")


def run(cli, helper, root, repeat, name, path, old, new):
    env, source, versions = setup(root, name, path, old, new)
    baseline = snapshot(root)
    rows = []
    for mode in ("check", "prove"):
        command = [cli, mode, source] + ([name] if mode == "prove" else [])
        prefix = b"OK: " if mode == "check" else f"PROVED: BinaryHeader {name} (".encode()
        for i, version, edit in schedule(source, versions, repeat):
            output, sample = measure(helper, command, root, env)
            if not output.startswith(prefix):
                raise RuntimeError(output)
            if i:
                rows.append(dict(mode=mode, version=version, edit=edit, **sample))

    for mode, options in (("session", []), ("session32", ["--cache-bytes", "33554432"])):
        with subprocess.Popen([cli, "check", "--session", *options, source], cwd=root, env=env,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            previous = session_check(proc, first=True)
            for i, version, edit in schedule(source, versions, repeat):
                sample = session_check(proc)
                writes = sample["os_write_bytes"]
                if writes is None or previous["os_write_bytes"] is None:
                    raise RuntimeError("session write counter unavailable")
                if i:
                    rows.append(dict(sample, mode=mode, version=version, edit=edit,
                                     os_write_bytes=writes - previous["os_write_bytes"]))
                previous = sample
            proc.stdin.write(b":quit\n")
            proc.stdin.flush()
            if proc.wait(timeout=10):
                raise RuntimeError("session failed")
    if snapshot(root).keys() != baseline.keys():
        raise RuntimeError("files left in the isolated tree")
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--repeat", type=int, default=3, help="cycles per edit direction, after warmup")
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--samples", action="store_true")
    output.add_argument("--compare-prove", type=Path, metavar="REFERENCE",
                        help="alternate prove with a reference compiler and emit paired CSV")
    output.add_argument("--proof-session", action="store_true",
                        help="compare two live prove sessions with cache disabled and default budget")
    output.add_argument("--compare-proof-session", type=Path, metavar="REFERENCE",
                        help="compare two live prove sessions with equal default cache budgets")
    output.add_argument("--compare-session", type=Path, metavar="REFERENCE",
                        help="compare two live check sessions on identical edits and emit paired CSV")
    args = parser.parse_args()
    if args.repeat < 1 or sys.platform not in ("darwin", "linux"):
        parser.error("requires macOS or Linux and a positive repeat count")
    with tempfile.TemporaryDirectory() as work:
        root = Path(work).resolve()
        helper = root / "wait"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", Path(__file__).with_name("benchmark-proof-wait.c"),
                        "-o", helper], check=True)
        # Detect counters that silently return zero, including on memory-backed filesystems.
        control = [sys.executable, "-B", "-c",
                   "import os; f=open('control', 'wb'); f.write(os.urandom(2**20)); f.flush(); os.fsync(f.fileno())"]
        _, sample = measure(helper, control, root, os.environ)
        if not sample["os_write_bytes"]:
            raise RuntimeError("control write invisible to OS counter; choose a disk-backed TMPDIR")
        metadata = json.dumps(dict(system=platform.platform(), repeat=args.repeat, control=sample))
        if args.compare_session or args.proof_session or args.compare_proof_session:
            reference = args.compare_session or args.compare_proof_session or args.cli
            print(metadata, file=sys.stderr)
            writer = csv.writer(sys.stdout, lineterminator="\n")
            writer.writerow("schema mib cycle version edited compiler ms peak_bytes os_write_bytes cache_bytes reused checked".split())
            for case in CASES:
                compare_session(args.cli.resolve(), reference.resolve(), root / case[0],
                                args.repeat, case, writer, proof=not args.compare_session,
                                disable_reference=args.proof_session)
            return
        if args.compare_prove:
            print(metadata, file=sys.stderr)
            writer = csv.writer(sys.stdout, lineterminator="\n")
            writer.writerow("schema cycle version edited compiler ms peak_bytes os_write_bytes".split())
            for case in CASES:
                compare(args.cli.resolve(), args.compare_prove.resolve(), helper, root / case[0],
                        args.repeat, case, writer)
            return
        print(metadata)
        for case in CASES:
            rows = run(args.cli.resolve(), helper, root / case[0], args.repeat, *case)
            if args.samples:
                print(json.dumps(dict(name=case[0], samples=rows)))
            for mode in ("check", "prove", "session", "session32"):
                for edit in (False, True):
                    group = [r for r in rows if r["mode"] == mode and r["edit"] == edit]
                    result = {k: statistics.median(r[k] for r in group) for k in group[0]
                              if k not in ("mode", "version", "edit", "os_write_bytes")}
                    print(json.dumps(dict(name=case[0], mode=mode, edit=edit, **result,
                                          total_writes=sum(r["os_write_bytes"] for r in group))), flush=True)


if __name__ == "__main__":
    main()
