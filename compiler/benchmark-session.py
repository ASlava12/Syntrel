"""Measure bounded session caches, validate every binary and sample clean builds."""
import argparse
import json
from pathlib import Path
import re
import statistics
import subprocess
import tempfile
import time

MAIN = """module app
from worker import value

function code() -> UInt[8]:
    match (value(7) % 251).try_as::[UInt[8]]():
        case Ok(n):
            return n
        case Err(_):
            return 255

@entry
function main() -> ExitStatus:
    return ExitStatus(code())
"""
WORKER = """module worker
public function value(seed: UInt[32]) -> UInt[32]:
    return seed + {}
"""
OBJECT = re.compile(r"AOT object (generated|reused), executable (linked|unchanged), (\d+) object cache bytes, functions: (\d+) reused, (\d+) generated, linker input: (\w+)")
CHECK = re.compile(r"OK: (\d+) functions, (\d+) reused, (\d+) checked, (\d+) cache bytes")


def mixed_edit(root, i):
    # Switch optimization with identical source bytes. Each ten-edit cycle
    # also changes a signature, adds/removes IO and adds/removes an import.
    phase = i % 10
    value = 1000 + i - (phase in (1, 6))
    option = "-O0" if 1 <= phase <= 5 else "-O2"
    source = WORKER.format(value)
    output = b""
    extra = root / "extra.lang"
    if 3 <= phase <= 8:
        source = source.replace("UInt[32]", "UInt[64]")
    if phase == 4:
        source = source.replace("    return", '    ignore stdout.write_line("changed")\n    return')
        output = b"changed\n"
    if 5 <= phase <= 7:
        source = source.replace("module worker", "module worker\nfrom extra import delta")
        source = source.replace(str(value), "delta()")
        if phase != 6:
            extra.write_text(f"module extra\npublic function delta() -> UInt[64]:\n    return {value}\n")
    elif phase == 8:
        extra.unlink()
    if phase not in (1, 6):
        (root / "worker.lang").write_text(source)
    return option, (value+7) % 251, output, 3 + int(5 <= phase <= 7)


def observe(path, expected, output=b""):
    result = subprocess.run([path], capture_output=True, timeout=10)
    if (result.returncode, result.stdout, result.stderr) != (expected, output, b""):
        raise AssertionError((expected, result))


def signature(path):
    info = path.stat()
    return info.st_ino, info.st_mtime_ns, info.st_ctime_ns


def resources(proc):
    proc.stdin.write(":resources\n")
    proc.stdin.flush()
    return json.loads(proc.stdout.readline())


def check_resources(info, request, size, obj, binary):
    if (info["requests"], info["ok"], info["semantic_bytes"], info["object_bytes"], info["transport"]) != (
            request, True, size, int(obj[2]), obj[5]):
        raise AssertionError((info, request, size, obj))
    if obj[1] == "linked":
        if info["report_transport"] == "pipe" and (not info["report_bytes"] or info["transport"] != "pipe"):
            raise AssertionError(info)
        if info["published_bytes"] != binary.stat().st_size or info["archive_bytes"] <= 0:
            raise AssertionError(info)
    elif info["report_transport"] != "none" or any(info[k] != 0 for k in ("archive_bytes", "report_bytes", "published_bytes")):
        raise AssertionError(info)


def measure(cli, edits, budget, interval, repeats=1, require_skip=False, with_resources=False,
            mixed=False, reference_cli=None):
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        main, worker = root / "main.lang", root / "worker.lang"
        binary, clean = root / "app", root / "clean"
        main.write_text(MAIN)
        worker.write_text(WORKER.format(1000))
        versions = {}
        if reference_cli:
            for label, tool in (("session", cli), ("reference", reference_cli)):
                versions[label] = subprocess.check_output([tool, "--version"], text=True, timeout=10).strip()
        times = []
        request = 0
        first = last = None
        file_archives = reports = streamed_reports = 0
        max_fds = None
        published_bytes = 0
        switches = semantic_rechecks = 0
        peak_semantic = peak_object = generated = compared = unchanged = 0
        with subprocess.Popen([cli, "build", "--session", "--cache-bytes", str(budget), main, binary],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True) as proc:
            try:
                def build(initial=False, command=""):
                    nonlocal switches, semantic_rechecks
                    nonlocal peak_semantic, peak_object, published_bytes
                    if not initial:
                        proc.stdin.write(command+"\n")
                        proc.stdin.flush()
                    for pattern in (OBJECT, CHECK):
                        line = proc.stdout.readline()
                        row = pattern.fullmatch(line.strip())
                        if not row:
                            raise AssertionError(line)
                        if pattern is OBJECT:
                            obj = row.groups()
                        else:
                            total, hits, misses, size = map(int, row.groups())
                    for _ in range(misses):
                        if not proc.stdout.readline().startswith("  "):
                            raise AssertionError("missing query diagnostics")
                    if total != functions or hits+misses != total or int(obj[3])+int(obj[4]) != total:
                        raise AssertionError((obj, row.groups()))
                    if command:
                        switches += 1
                        semantic_rechecks += misses
                        if int(obj[3]):
                            raise AssertionError(("optimization switch", command, obj, hits, misses))
                    if size + int(obj[2]) > budget or int(obj[2]) > budget//2:
                        raise AssertionError((budget, size, obj))
                    if list(root.glob(".new-lang-link*")):
                        raise AssertionError("temporary linker data survived publication")
                    peak_semantic = max(peak_semantic, size)
                    peak_object = max(peak_object, int(obj[2]))
                    if obj[1] == "linked":
                        published_bytes += binary.stat().st_size
                    return obj, size

                def sample(obj, current_size):
                    nonlocal first, last, request, file_archives, reports, streamed_reports, max_fds
                    if not with_resources:
                        return
                    request += 1
                    last = resources(proc)
                    check_resources(last, request, current_size, obj, binary)
                    if first is None:
                        first = last
                    if last["transport"] == "file":
                        file_archives += last["archive_bytes"]
                    if last["report_transport"] == "pipe":
                        streamed_reports += last["report_bytes"]
                    elif last["report_transport"] == "file":
                        if last["report_bytes"] is None:
                            reports = None
                        elif reports is not None:
                            reports += last["report_bytes"]
                    if last["open_fds"] is not None:
                        max_fds = max(max_fds or 0, last["open_fds"])

                option = "-O2"
                for i in range(edits+1):
                    previous = option
                    if mixed:
                        option, expected, output, functions = mixed_edit(root, i)
                    else:
                        expected, output, functions = (1007+i) % 251, b"", 3
                        if i:
                            worker.write_text(WORKER.format(i+1000))
                    start = time.monotonic_ns()
                    obj, current_size = build(not i, ":opt "+option if previous != option else "")
                    elapsed = (time.monotonic_ns()-start)/1e6
                    sample(obj, current_size)
                    if i:
                        times.append(elapsed)
                        generated += int(obj[4])
                    if obj[1] != "linked" or not int(obj[4]):
                        raise AssertionError((i, obj))
                    observe(binary, expected, output)
                    if i % interval == 0 or i == edits:
                        for tool in ([cli, reference_cli] if reference_cli else [cli]):
                            clean.unlink(missing_ok=True)
                            subprocess.run([tool, "build", option, main, clean], check=True, timeout=30)
                            observe(clean, expected, output)
                            if list(root.glob(".new-lang-link*")):
                                raise AssertionError("temporary linker data survived clean build")
                        if reference_cli:
                            # Replace this session's own publication with the same
                            # sources but a visibly different execution policy.
                            subprocess.run([reference_cli, "build", option, "--steps", "1", main, binary],
                                           check=True, timeout=30)
                            limited = subprocess.run([binary], capture_output=True, timeout=10)
                            if limited.returncode != 1 or limited.stdout or b"error[E_LIMIT]" not in limited.stderr:
                                raise AssertionError((i, "unexpected reference output", limited))
                            restored, current_size = build()
                            sample(restored, current_size)
                            if restored[1] != "linked":
                                raise AssertionError((i, "foreign executable was accepted", restored))
                            observe(binary, expected, output)
                        compared += 1
                        for _ in range(repeats):
                            before = signature(binary)
                            repeated, current_size = build()
                            sample(repeated, current_size)
                            if repeated[1] == "unchanged":
                                if signature(binary) != before or repeated[5] != "none":
                                    raise AssertionError("unchanged executable was rewritten")
                                unchanged += 1
                            elif require_skip:
                                raise AssertionError((i, "unexpected relink", repeated))
                        observe(binary, expected, output)
                    if i and i % 100 == 0:
                        print(f"{i} edits checked", flush=True)
                proc.communicate(":quit\n", timeout=10)
                if proc.returncode:
                    raise AssertionError(proc.returncode)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
        summary = dict(edits=edits, mixed=mixed, budget=budget, semantic_peak_bytes=peak_semantic,
                    object_peak_bytes=peak_object, generated_after_initial=generated,
                    optimization_switches=switches, semantic_rechecks_on_switch=semantic_rechecks,
                    clean_checks=compared, repeats=compared*repeats, unchanged_repeats=unchanged,
                    published_executable_bytes=published_bytes,
                    median_ms=round(statistics.median(times), 3),
                    p95_ms=round(sorted(times)[(95*len(times)-1)//100], 3))
        if versions:
            summary.update(versions=versions, reference_checks=compared, restored_outputs=compared)
        if with_resources:
            summary.update(first=first, last=last, max_idle_fds=max_fds,
                           temporary_archive_file_bytes=file_archives, report_file_bytes=reports, report_pipe_bytes=streamed_reports)
        return summary


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", default="build/compiler/new-lang")
    parser.add_argument("--edits", type=int, default=1000)
    parser.add_argument("--cache-bytes", type=int, default=8388608)
    parser.add_argument("--compare-every", type=int, default=100)
    parser.add_argument("--repeats", type=int, default=1)
    parser.add_argument("--require-skip", action="store_true", help="fail if an unchanged rebuild relinks")
    parser.add_argument("--resources", action="store_true")
    parser.add_argument("--reference-cli", help="check clean builds and output replacement with a second compiler")
    parser.add_argument("--mixed", action="store_true", help="rotate optimization, ABI, effects and imports")
    args = parser.parse_args()
    if args.edits < 1 or args.repeats < 1 or args.compare_every < 1 or args.cache_bytes < 0:
        parser.error("edits, repeats and interval must be positive, cache size nonnegative")
    print(json.dumps(measure(args.cli, args.edits, args.cache_bytes, args.compare_every,
                             args.repeats, args.require_skip, args.resources, args.mixed, args.reference_cli)))
