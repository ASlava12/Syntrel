"""Measure checked CSV input with reversed columns, alternating compiler builds."""
import argparse
from pathlib import Path
import statistics
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path, nargs="+")
parser.add_argument("--cells", type=int, default=200_000)
parser.add_argument("--widths", type=int, nargs="+", default=[4, 32, 128])
parser.add_argument("--repeats", type=int, default=5)
args = parser.parse_args()
if min(args.cells, args.repeats, *args.widths) < 1:
    parser.error("cells, repeats and widths must be positive")

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    for width in args.widths:
        names = [f"field_{i}" for i in range(width)]
        rows = max(1, args.cells // width)
        declarations = "\n".join(f"    {name}: UInt[32]" for name in names)
        checks = "\n".join(f"            assert row.{name} == {i}" for i, name in enumerate(names))
        source = root / "table.lsyn"
        source.write_text(f"""from std import csv

@derive(StrictDeserialize)
struct Row:
{declarations}

@entry
function main() -> Result[Unit]:
    var input = csv.typed_rows::[Row]()
    var count: UInt[64] = 0
    with val src = stdin.chunks():
        for row from input.read(inout src)?:
{checks}
            count += 1
    assert count == {rows}
    return Ok(())
""")
        data = root / "data.csv"
        header = ",".join(reversed(names)) + "\r\n"
        line = ",".join(str(i) for i in reversed(range(width))) + "\r\n"
        data.write_bytes(header.encode() + line.encode() * rows)
        apps = []
        for i, cli in enumerate(args.compiler):
            exe = root / f"run-{i}"
            subprocess.run([cli.resolve(), "build", "-O2", source, exe], check=True)
            apps.append((cli, exe, []))
        for trial in range(args.repeats + 1):
            for cli, exe, samples in (apps if trial % 2 else reversed(apps)):
                with data.open("rb") as src:
                    start = time.perf_counter()
                    subprocess.run([exe], stdin=src, check=True)
                    elapsed = time.perf_counter() - start
                if trial:
                    samples.append(elapsed)
        for cli, _, samples in apps:
            median = statistics.median(samples)
            print(f"{cli} width={width} rows={rows} median={median:.4f}s "
                  f"cells/s={rows * width / median:.0f} samples={[round(x, 4) for x in samples]}", flush=True)
