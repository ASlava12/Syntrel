"""Run every required sanitizer suite and reject skipped or missing tests."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

REQUIRED = ("runtime_asan_ubsan", "runtime_tsan", "aot_asan", "native_result_asan", "aot_tsan")


def verify(report):
    cases = ET.parse(report).findall(".//testcase")
    errors = []
    for name in REQUIRED:
        matches = [case for case in cases if case.get("name") == name]
        if len(matches) != 1:
            errors.append(f"{name}: expected one result, found {len(matches)}")
            continue
        case = matches[0]
        if case.get("status") != "run" or any(case.find(tag) is not None for tag in ("skipped", "failure", "error")):
            errors.append(f"{name}: did not pass (status {case.get('status')})")
    if errors:
        raise ValueError("\n".join(errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    args = parser.parse_args()
    build = args.build.resolve()
    # Never accept a report left by a prior invocation, even if CTest exits zero.
    report = build / "sanitizers.xml"
    report.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as temp:
        fresh = Path(temp) / report.name
        result = subprocess.run([
            "ctest", "--test-dir", build, "--no-tests=error", "--output-on-failure",
            "-R", "^(" + "|".join(REQUIRED) + ")$", "--output-junit", fresh,
        ])
        if fresh.is_file():
            fresh.replace(report)
    try:
        verify(report)
    except (OSError, ET.ParseError, ValueError) as error:
        print(f"Sanitizer verification failed: {error}", file=sys.stderr)
        return 1
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())
