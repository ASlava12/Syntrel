"""Run required host sanitizers and optionally audit task object targets."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

REQUIRED = ("runtime_asan_ubsan", "runtime_tsan", "aot_asan", "native_result_asan", "aot_tsan")
SOURCE = Path(__file__).resolve().parent / "tests/fixtures/task_borrow.lsyn"


def host_results(report):
    cases = ET.parse(report).findall(".//testcase")
    results = {}
    for name in REQUIRED:
        matches = [case for case in cases if case.get("name") == name]
        if len(matches) != 1:
            results[name] = "duplicate" if matches else "missing"
            continue
        case = matches[0]
        if any(case.find(tag) is not None for tag in ("failure", "error")):
            results[name] = "failed"
        elif case.find("skipped") is not None or case.get("status") in ("disabled", "notrun"):
            results[name] = "skipped"
        elif case.get("status") != "run":
            results[name] = "unknown"
        elif name.startswith("aot_"):
            mode = name.removeprefix("aot_")
            lines = case.findtext("system-out", "").splitlines()
            missing = [level for level in ("O0", "O2")
                       if f"task_borrow {level} {mode} passed" not in lines]
            results[name] = "missing task_borrow " + ", ".join(missing) if missing else "passed"
        else:
            results[name] = "passed"
    return results


def probe(cli, obj, name, triple):
    obj.unlink(missing_ok=True)
    result = subprocess.run([cli, "emit-object", SOURCE, "trial", obj, name, "--report"],
                            capture_output=True, text=True, timeout=60)
    if result.returncode:
        reason = result.stderr.partition("\n")[0]
        # Only known runtime restrictions count as unsupported. Compiler
        # crashes, other E_TARGET errors and unexpected files fail the audit.
        expected = None
        if name in ("linux-mips", "linux-mipsle"):
            expected = "MIPS O32 packed functions support only the bigint, blob, list and float runtimes"
        elif name in ("riscv64-none", "riscv64-virt"):
            expected = f"{triple} cannot use runtime blob via trial"
        if (result.returncode == 1 and not obj.exists() and expected
                and reason == "error[E_TARGET]: " + expected):
            return dict(object="unsupported", reason=reason)
        return dict(object="failed", exit_code=result.returncode, reason=reason)
    lines = result.stdout.splitlines()
    size = obj.stat().st_size if obj.is_file() else 0
    # LLVM expands omitted Android vendors. XCOFF prefixes code symbols with a dot.
    normalized = triple if "-unknown-" in triple else triple.replace("-linux-android", "-unknown-linux-android")
    symbols = (".syntrel_tasks_managed",) if name == "aix-ppc64" else ("syntrel_tasks_managed", "_syntrel_tasks_managed")
    required = {f"target\t{normalized}", f"object_bytes\t{size}", "entry\tsyntrel_entry_values",
                "runtime\tblob", "runtime\ttasks"}
    if not size or not required.issubset(lines) or not any(
            f"undefined\t{symbol}" in lines for symbol in symbols):
        return dict(object="failed", reason="missing object or inconsistent task ABI report")
    return dict(object="emitted", object_bytes=size, object_sha256=hashlib.sha256(obj.read_bytes()).hexdigest())


def write_matrix(cli, path, host, exit_code):
    rows = subprocess.check_output([cli, "targets"], text=True, timeout=30).splitlines()
    targets = {}
    with tempfile.TemporaryDirectory(dir=path.parent) as temp:
        for row in rows:
            name, triple = row.split("\t")
            if not name or not triple or name in targets:
                raise ValueError(f"invalid target row: {row!r}")
            info = probe(cli, Path(temp) / "trial.o", name, triple)
            targets[name] = dict(triple=triple, blob_runtime="not_run", runtime="not_run", aot="not_run", **info)
    if not targets:
        raise ValueError("empty target list")
    matrix = dict(revision=os.getenv("GITHUB_SHA"), cli_sha256=hashlib.sha256(cli.read_bytes()).hexdigest(),
                  probe="task_borrow.lsyn:trial",
                  host=dict(system=platform.system(), machine=platform.machine(),
                            ctest_exit=exit_code, tests=host), targets=targets)
    path.write_text(json.dumps(matrix, indent=2) + "\n")
    for state in ("emitted", "unsupported", "failed"):
        names = [name for name, info in targets.items() if info["object"] == state]
        print(f"task_borrow objects {state}: {len(names)}", *([] if state == "emitted" else names))
    if any(info["object"] == "failed" for info in targets.values()):
        raise ValueError(f"task object verification failed, see {path}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--matrix", action="store_true", help="probe all object targets with the built CLI")
    args = parser.parse_args()
    build = args.build.resolve()
    # Never accept a report left by a prior invocation, even if CTest exits zero.
    report = build / "sanitizers.xml"
    matrix = build / "safety-matrix.json"
    report.unlink(missing_ok=True)
    matrix.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as temp:
        fresh = Path(temp) / report.name
        result = subprocess.run([
            "ctest", "--test-dir", build, "--no-tests=error", "--output-on-failure",
            "--test-output-size-passed", "65536",
            "-R", "^(" + "|".join(REQUIRED) + ")$", "--output-junit", fresh,
        ])
        if fresh.is_file():
            fresh.replace(report)
    try:
        host = host_results(report)
        if args.matrix:
            write_matrix(build / "compiler/syntrel", matrix, host, result.returncode)
        errors = [f"{name}: {status}" for name, status in host.items() if status != "passed"]
        if errors:
            raise ValueError("\n".join(errors))
    except (OSError, ET.ParseError, ValueError, subprocess.SubprocessError) as error:
        print(f"Sanitizer verification failed: {error}", file=sys.stderr)
        return 1
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())
