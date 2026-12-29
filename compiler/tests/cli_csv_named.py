"""CSV headers and field names, checked against Python with reordered columns."""
import csv
import io
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixture = Path(__file__).parent / "fixtures/csv_named.lsyn"
example = Path(__file__).resolve().parents[2] / "examples/protocol/csv_objects.lsyn"


def modes(source, app):
    subprocess.run([cli, "build", "-O2", source, app], check=True, timeout=45)
    return ([cli, "start", source], [cli, "start-jit", source], [app])


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "app"
    for cmd in modes(fixture, app):
        subprocess.run(cmd, check=True, timeout=30)

    rng = random.Random(918)
    keys = ["id", "雪", "a,b", 'a"b', "line\nbreak", " Price ", "🌳"]
    records = [{name: rng.choice(["", "007", "tea, coffee", "\n", '"', "雪", "🌳"])
                for name in keys} for _ in range(60)]
    samples = []
    for sep in (",", "\t", "🌳"):
        rng.shuffle(keys)
        buf = io.StringIO(newline="")
        writer = csv.DictWriter(buf, keys, delimiter=sep)
        writer.writeheader()
        writer.writerows(records)
        samples.append((sep, buf.getvalue().encode()))
    for cmd in modes(example, app):
        for sep, data in samples:
            result = subprocess.run([*cmd, sep], input=data, capture_output=True, check=True, timeout=25)
            assert [json.loads(row) for row in result.stdout.splitlines()] == records
        for data, reason in [(b"", b"MissingHeader"), (b"a,,b\n1,2,3", b"EmptyName"),
                             (b"a,a\nx,y", b"DuplicateName"), (b"a,b\nx", b"CSV row 2 expected 2 fields, got 1")]:
            result = subprocess.run(cmd, input=data, capture_output=True, timeout=15)
            assert result.returncode == 1 and not result.stdout and reason in result.stderr, result

    # Exercise multiple sorted index pages, then force a repeated key late in the header.
    columns = [f"field{i}" for i in range(350)]
    rng.shuffle(columns)
    data = (",".join(columns) + "\n" + ",".join(reversed(columns))).encode()
    result = subprocess.run([app], input=data, capture_output=True, check=True, timeout=15)
    assert json.loads(result.stdout) == dict(zip(columns, reversed(columns)))
    result = subprocess.run([app], input=",".join(columns + columns[:1]).encode(), capture_output=True, timeout=15)
    assert result.returncode == 1 and b"DuplicateName" in result.stderr and not result.stdout, result

    # The cursor keeps the header while previous rows can be released.
    subprocess.run([cli, "build", "-O2", "--blob-live-bytes", "262144", example, app],
                   check=True, timeout=45)
    data = b'id,name,price\r\n' + b'007,"tea, coffee",1.25\r\n' * 50000
    result = subprocess.run([app], input=data, capture_output=True, check=True, timeout=30)
    assert result.stdout == b'{"id":"007","name":"tea, coffee","price":"1.25"}\n' * 50000
