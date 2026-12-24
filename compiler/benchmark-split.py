"""Measure whole-process interpreter runs with a fixed number of split fields."""
import argparse
from pathlib import Path
import statistics
import subprocess
import tempfile
import time

PROGRAM = """from std import text

@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    val line = files.read_text(args[0])?
    var count = 0
    var length: UInt[64] = 0
    for part in text.split(line, ","):
        length += part.byte_length()
        count += 1
    assert count == 513
    assert length + 512 == line.byte_length()
    return Ok(ExitStatus(0))
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    root = Path(__file__).resolve().parents[1]
    parser.add_argument("--cli", type=Path, default=root / "build/compiler/new-lang")
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--runs", type=int, default=11)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    commands = [("current", args.cli)]
    if args.baseline:
        commands.insert(0, ("baseline", args.baseline))
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "split.lang"
        source.write_text(PROGRAM)
        data = Path(work) / "input.txt"
        for kib in (8, 512, 2048):
            data.write_bytes((b"x" * (2 * kib - 1) + b",") * 512)
            samples = {label: [] for label, _ in commands}
            for run in range(args.runs + 1):
                for label, cli in (commands if run % 2 == 0 else reversed(commands)):
                    start = time.perf_counter_ns()
                    subprocess.run([cli, "start", "--blob-live-bytes", "67108864", source, data],
                                   check=True, timeout=60)
                    if run:
                        samples[label].append((time.perf_counter_ns() - start) / 1e6)
            for label, times in samples.items():
                print(f"{kib:4} KiB  {label:8}  median {statistics.median(times):8.2f} ms")


if __name__ == "__main__":
    main()
