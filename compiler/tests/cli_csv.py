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
    samples = []
    for sep in (",", ";", "\t", "|", "я", "⊞", "🌳"):
        data = io.StringIO(newline="")
        records = [*table, [sep, "🌲", f"L{sep}R", "⊢", "🌴"]]
        csv.writer(data, delimiter=sep).writerows(records)
        samples.append((sep, records, data.getvalue().encode()))
    for cmd in modes(example, app):
        for sep, expected, raw in samples:
            args = cmd if sep == "," else [*cmd, sep]
            result = subprocess.run(args, input=raw, capture_output=True, check=True, timeout=30)
            assert [json.loads(row) for row in result.stdout.split(b"\n")[:-1]] == expected, args
        bad = subprocess.run(cmd, input=b'1,ok\n2,"oops\n3,x', capture_output=True, timeout=10)
        assert bad.returncode == 1 and bad.stdout == b'["1","ok"]\n' and b"CSV row 2" in bad.stderr and b"UnclosedQuote" in bad.stderr, bad
        invalid = subprocess.run([*cmd, "ab"], input=b"x,y", capture_output=True, timeout=10)
        assert invalid.returncode == 1 and not invalid.stdout and b"ExpectedSingleCharacter" in invalid.stderr, invalid
    for cmd in modes(fixtures / "csv_roundtrip.lsyn", app):
        for sep, expected, raw in samples:
            args = cmd if sep == "," else [*cmd, sep]
            result = subprocess.run(args, input=raw, capture_output=True, check=True, timeout=30)
            parsed = csv.reader(io.StringIO(result.stdout.decode(), newline=""), delimiter=sep, strict=True)
            assert list(parsed) == expected, args

    reject = Path(work) / "reject.lsyn"
    reject.write_text('from std import csv\nval bad = csv.Separator("", b"", b"")\n')
    out = subprocess.run([cli, "check", reject], capture_output=True, timeout=10)
    assert out.returncode == 1 and b"E_VISIBILITY" in out.stderr, out

    # More than a MiB of data, with each record below the active blob limits.
    flags = ["--blob-bytes", "1024", "--blob-live-bytes", "16384"]
    line = b'a,"' + b"x" * 250 + b'\r\ny"\r\n'
    batch = line * 4096
    subprocess.run([cli, "build", "-O2", *flags, fixtures / "csv_roundtrip.lsyn", app], check=True, timeout=40)
    result = subprocess.run([app], input=batch, capture_output=True, check=True, timeout=30)
    assert result.stdout == batch
