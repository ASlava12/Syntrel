"""Measure JSON array output with a counting sink and a regular file."""
import argparse
from pathlib import Path
import statistics
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path, nargs="+")
parser.add_argument("--rows", type=int, default=1_000_000)
parser.add_argument("--repeats", type=int, default=5)
args = parser.parse_args()
if args.rows < 1 or args.repeats < 1:
    parser.error("rows and repeats must be positive")

example = Path(__file__).resolve().parents[1] / "examples/protocol/pack_json_lines.lsyn"
source = example.read_text()
counter = """from std import json
from std.writer import ByteOutput

struct Count:
    var total: UInt[64] = 0

impl ByteOutput[Unit] for Count:
    function write_bytes(inout self: Self, data: Bytes) -> Result[Unit, Unit]:
        self.total += data.byte_length()
        return Ok(())

@entry
function main() -> Result[Unit]:
    var out = json.array_writer_to(Count())
    for i in range(0, ROWS):
        out.write(i)?
    assert out.finish()?.total == TOTAL
    return Ok(())
"""
digits = sum(len(str(i)) for i in range(args.rows))
counter = counter.replace("ROWS", str(args.rows)).replace("TOTAL", str(digits + args.rows + 1))
assert source.count("json.array_writer()") == 1
cases = {"count": counter, "direct": source,
         "buffered": source.replace("json.array_writer()", "json.array_writer(buffer_bytes = 1024)")}
row = b'{"value":1}'
expected = b"[" + (row + b",") * (args.rows - 1) + row + b"]"
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    data, result = root / "input", root / "result"
    data.write_bytes((row + b"\n") * args.rows)
    apps = []
    for mode, program in cases.items():
        path = root / (mode + ".lsyn")
        path.write_text(program)
        for i, cli in enumerate(args.compiler):
            exe = root / f"{mode}-{i}"
            subprocess.run([cli.resolve(), "build", "-O2", path, exe], check=True)
            apps.append((mode, cli, exe))
    times = {exe: [] for _, _, exe in apps}
    for _ in range(args.repeats):
        for mode, cli, exe in apps:
            with data.open("rb") as src, result.open("wb") as dst:
                start = time.perf_counter()
                subprocess.run([exe], stdin=src, stdout=dst, check=True)
                times[exe].append(time.perf_counter() - start)
            if result.read_bytes() != (b"" if mode == "count" else expected):
                raise RuntimeError(f"unexpected output from {cli} in {mode}")
        apps.append(apps.pop(0))
    for mode, cli, exe in apps:
        samples = times[exe]
        print(mode, cli, f"median={statistics.median(samples):.4f}s", [round(x, 4) for x in samples])
