"""Measure idle compiler RSS after checking four large imported source files."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import tempfile


def measure(cli, main, requests):
    samples = []
    with subprocess.Popen([cli, "check", "--session", "--cache-bytes", "0", main],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True) as proc:
        try:
            for i in range(requests):
                if i:
                    proc.stdin.write("\n")
                    proc.stdin.flush()
                row = proc.stdout.readline()
                if row.strip() != "OK: 5 functions, 0 reused, 5 checked, 0 cache bytes":
                    raise AssertionError(row)
                for _ in range(5):
                    if "cache disabled" not in proc.stdout.readline():
                        raise AssertionError("unexpected retained query")
                # An external sample works with older compilers too. Both
                # Darwin and Linux ps report rss in KiB.
                samples.append(int(subprocess.check_output(
                    ["ps", "-o", "rss=", "-p", str(proc.pid)], timeout=5, text=True)))
            proc.communicate(":quit\n", timeout=10)
            if proc.returncode:
                raise AssertionError(proc.returncode)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    return dict(cli=cli, idle_kib=samples, median_kib=statistics.median(samples))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", default="build/compiler/new-lang")
    parser.add_argument("--reference")
    parser.add_argument("--requests", type=int, default=5)
    args = parser.parse_args()
    if args.requests < 1:
        parser.error("requests must be positive")
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        main = root / "main.lang"
        imports = "".join(f"from part{i} import f{i}\n" for i in range(4))
        main.write_text(f"module app\n{imports}function total() -> Int:\n    return f0()+f1()+f2()+f3()\n")
        for i in range(4):
            (root / f"part{i}.lang").write_text(
                f"module part{i}\npublic function f{i}() -> Int:\n    return {i}\n#" + "a"*(3750*1024))
        for tool in (args.reference, args.cli):
            if tool:
                print(json.dumps(measure(tool, main, args.requests)))
