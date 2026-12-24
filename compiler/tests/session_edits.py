"""Exercise repeated body edits on the telemetry application in one CLI session."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--edits", type=int, default=40)
    args = parser.parse_args()
    if args.edits < 1:
        parser.error("--edits must be positive")
    example = Path(__file__).resolve().parents[2] / "examples/working/telemetry_report.lang"
    original = example.read_text()
    increment = "stats.sequence += 1"
    if original.count(increment) != 1:
        raise AssertionError("Expected one sequence increment in the telemetry example")
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        source = root / example.name
        source.write_text(original)
        left, right = root / "left", root / "right"
        left.write_text("12\n")
        right.write_text("-4\n")
        output = root / "report"
        process = subprocess.Popen(
            [args.compiler.resolve(), "build", "--session", source, output],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        sizes = []
        try:
            for index in range(args.edits + 1):
                delta = 1 + index % 9
                if index:
                    source.write_text(original.replace(increment, f"stats.sequence += {delta}"))
                    process.stdin.write("\n")
                    process.stdin.flush()
                for line in process.stdout:
                    if line.startswith("error["):
                        raise AssertionError(line)
                    if line.startswith("AOT object "):
                        break
                else:
                    raise AssertionError("Session stopped before completing the build")
                counts = re.search(r"(\d+) object cache bytes, functions: (\d+) reused, (\d+) generated", line)
                if not counts:
                    raise AssertionError(line)
                size, reused, generated = map(int, counts.groups())
                if not index:
                    total = generated
                    if total < 2 or reused:
                        raise AssertionError(line)
                elif (reused, generated) != (total - 1, 1):
                    raise AssertionError(line)
                if size > 4 * 1024 * 1024 or not size:
                    raise AssertionError(line)
                sizes.append(size)
                report = json.loads(subprocess.check_output([output, left, right, "--json"], timeout=10))
                if report["sequence"] != delta * 2 or report["mean"] != {"numerator": 8, "denominator": 2}:
                    raise AssertionError(report)
                if list(root.glob(".new-lang-link*")):
                    raise AssertionError("Temporary files survived linking")
        finally:
            process.communicate(":quit\n", timeout=10)
        if process.returncode:
            raise AssertionError("Build session failed")
        print(f"{len(sizes)} builds, {total} functions, AOT cache {min(sizes)}..{max(sizes)} bytes")


if __name__ == "__main__":
    main()
