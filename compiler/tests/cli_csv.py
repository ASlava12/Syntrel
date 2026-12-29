"""Cross-check UTF-8 CSV streaming in both directions with Python's csv module."""
import csv
import io
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixtures = Path(__file__).parent / "fixtures"
example = Path(__file__).resolve().parents[2] / "examples/protocol/csv_to_json.lsyn"


def modes(source, app, flags=()):
    subprocess.run([cli, "build", "-O2", *flags, source, app], check=True, timeout=40)
    return ([cli, "start", *flags, source], [cli, "start-jit", *flags, source], [app])


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "app"
    for cmd in modes(fixtures / "csv_rows.lsyn", app):
        subprocess.run(cmd, check=True, timeout=30)

    rng = random.Random(916)
    table = [["", "🌳", "a,b", '"', "a\rb\nc\r\nd", "  "], [""]]
    for _ in range(250):
        table.append(["".join(rng.choices('ab \t",\r\n雪я🌳', k=rng.randrange(24)))
                      for _ in range(rng.randrange(1, 7))])
    data = io.StringIO(newline="")
    csv.writer(data).writerows(table)
    raw = data.getvalue().encode()
    for cmd in modes(example, app):
        result = subprocess.run(cmd, input=raw, capture_output=True, check=True, timeout=30)
        assert [json.loads(row) for row in result.stdout.split(b"\n")[:-1]] == table, cmd
        bad = subprocess.run(cmd, input=b'1,ok\n2,"oops\n3,x', capture_output=True, timeout=10)
        assert bad.returncode == 1 and bad.stdout == b'["1","ok"]\n' and b"CSV row 2" in bad.stderr and b"UnclosedQuote" in bad.stderr, bad
    for cmd in modes(fixtures / "csv_roundtrip.lsyn", app):
        result = subprocess.run(cmd, input=raw, capture_output=True, check=True, timeout=30)
        assert list(csv.reader(io.StringIO(result.stdout.decode(), newline=""), strict=True)) == table, cmd

    # More than a MiB of data, with each record below the active blob limits.
    flags = ["--blob-bytes", "1024", "--blob-live-bytes", "16384"]
    line = b'a,"' + b"x" * 250 + b'\r\ny"\r\n'
    batch = line * 4096
    subprocess.run([cli, "build", "-O2", *flags, fixtures / "csv_roundtrip.lsyn", app], check=True, timeout=40)
    result = subprocess.run([app], input=batch, capture_output=True, check=True, timeout=30)
    assert result.stdout == batch
