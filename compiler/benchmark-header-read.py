"""Pair AOT header scans on successful and truncated input with a reference compiler."""
import argparse
import csv
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

EXAMPLES = Path(__file__).resolve().parents[1] / "examples/protocol"


def source(name, complete, count):
    if name == "Envelope":
        schema = (EXAMPLES / "header_nested.lsyn").read_text().split("function packet(")[0]
        sample = r'b"\x00\x16\x03ABCxyzI\x02hiI\x00I\x00I\x02hi!"'
        short = 19
        check = "value.total == 22 and end == 21"
    else:
        udp = (EXAMPLES / "standards/udp.lsyn").read_text()
        schema = udp[udp.index("@derive"):udp.index("@derive(BinaryHeader)\npublic struct Datagram:")]
        sample = r'b"\x00\x00\x00\x00\x00\x08\x90\x12"'
        short = 7
        check = "value.length == 8 and end == 8"
    if complete:
        outcome = "case Ok(Some((value, end))):\n                assert " + check
    else:
        sample += f"[:{short}]"
        outcome = "case Ok(None):\n                assert true"
    return schema + f"""
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    var raw = {sample}
    val size = raw.byte_length()
    for _ in range(10):
        raw = raw + raw
    for i in range(0 as UInt[64], {count}):
        val at = (i % 1024) * size
        match scan_{name}(raw[at:at + size]):
            {outcome}
            case _:
                assert false
    return Ok(ExitStatus(0))
"""


def compare(root, tools, name, mode, count, writer):
    src = root / "speed.lsyn"
    src.write_text(source(name, mode == "full", count))
    for tag, cli in tools.items():
        subprocess.run([cli, "build", "-O2", src, root / tag], check=True)
    stats = {tag: [] for tag in tools}
    for i in range(9):
        for tag in (tools if i % 2 else reversed(tools)):
            start = time.perf_counter_ns()
            subprocess.run([root / tag], check=True)
            elapsed = (time.perf_counter_ns() - start) / 1e6
            if i:
                stats[tag].append(elapsed)
                writer.writerow([name, mode, i, tag, count, elapsed])
    print(name, mode, {k: statistics.median(v) for k, v in stats.items()}, file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--reference", type=Path, required=True)
    args = parser.parse_args()
    tools = {"before": args.reference.resolve(), "after": args.cli.resolve()}
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["schema", "case", "repeat", "compiler", "iterations", "ms"])
    with tempfile.TemporaryDirectory() as work:
        for name, count in (("Envelope", 300_000), ("Header", 10_000_000)):
            for mode in ("full", "short"):
                compare(Path(work), tools, name, mode, count, writer)


if __name__ == "__main__":
    main()
