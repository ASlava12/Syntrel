"""Check pilot binaries from a live session against clean builds and the oracle."""
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
from log_corpus import corpus
from log_reference import summarize


def run(binary, args, data):
    child = subprocess.run([binary, *args], input=data, capture_output=True, timeout=15)
    return child.returncode, child.stdout, child.stderr


def compare(cli, source, root):
    live, clean, records = root / "live", root / "clean", root / "input.jsonl"
    cases = [(payload, summarize(io.BytesIO(payload))) for payload in corpus()]
    with subprocess.Popen([cli, "build", "--session", source, live], text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        try:
            for request, (command, level, trace) in enumerate((
                    (None, "-O2", False), (":trace on", "-O2", True),
                    (":opt -O0", "-O0", True), (":trace off", "-O0", False)), 1):
                proc.stdin.write((command+"\n" if command else "")+":resources\n")
                proc.stdin.flush()
                report = []
                for line in proc.stdout:
                    if line.startswith("{"):
                        stats = json.loads(line)
                        break
                    report.append(line)
                else:
                    raise AssertionError(report)
                if not stats["ok"] or stats["requests"] != request or not stats["published_bytes"]:
                    raise AssertionError((stats, report))
                flags = ["--trace"] if trace else []
                clean.unlink(missing_ok=True)
                subprocess.run([cli, "build", level, *flags, source, clean], check=True, timeout=60)
                for index, (payload, expected) in enumerate(cases):
                    records.write_bytes(payload)
                    for args, data in (([], payload), ([records], b"")):
                        for binary in (live, clean):
                            actual = run(binary, args, data)
                            if actual != expected:
                                raise AssertionError((level, trace, binary, index, args, expected, actual))
            proc.communicate(":quit\n", timeout=10)
            if proc.returncode:
                raise AssertionError(proc.returncode)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    print(f"{len(cases)} datasets x 2 sources x 4 configurations x 2 builds")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        compare(*sys.argv[1:], Path(work))
