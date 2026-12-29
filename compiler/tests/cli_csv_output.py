"""Check typed CSV output against Python's reader, including streaming failures."""
import csv
import io
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixture = Path(__file__).parent / "fixtures/csv_output.lsyn"
example = Path(__file__).resolve().parents[2] / "examples/protocol/sites_to_csv.lsyn"


def modes(source, app):
    subprocess.run([cli, "build", "-O2", source, app], check=True, timeout=60)
    return ([cli, "start", source], [cli, "start-jit", source], [app])


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "app"
    for cmd in modes(fixture, app):
        subprocess.run(cmd, check=True, timeout=40)

    rng = random.Random(920)
    wire = bytearray()
    expected = [["domain", "port", "enabled", "note"]]
    for i in range(250):
        note = rng.choice([None, "🌳", "雪", "x\r\ny", 'a,"b"', "\t", "yes;no"])
        port = rng.randrange(1, 65536)
        enabled = rng.choice([True, False])
        host = f"site{i}.test"
        wire.extend(json.dumps(dict(note=note, port=port, enabled=enabled, domain=host)).encode() + b"\n")
        expected.append([host, str(port), str(enabled).lower(), note or ""])
    for cmd in modes(example, app):
        empty = subprocess.run(cmd, input=b"", capture_output=True, check=True, timeout=10)
        assert empty.stdout == b"domain,port,enabled,note\r\n", empty
        for sep in (",", "\t", ";", "🌳"):
            result = subprocess.run([*cmd, sep], input=wire, capture_output=True, check=True, timeout=30)
            rows = csv.reader(io.StringIO(result.stdout.decode(), newline=""), delimiter=sep, strict=True)
            assert list(rows) == expected
        for prefix, output in [(b"", b""), (b'{"domain":"x"}\n', empty.stdout + b'x,443,true,""\r\n')]:
            bad = subprocess.run(cmd, input=prefix + b'{"domain":"y","note":""}', capture_output=True, timeout=10)
            assert bad.returncode == 1 and bad.stdout == output and b"Encoding" in bad.stderr, bad

    reject = Path(work) / "reject.lsyn"
    for derive, fields, detail in [
        ("Deserialize", "key: Text", "requires @derive(Serialize)"),
        ("Serialize", "key: List[Int]", "not defined for"),
        ("Serialize", "key: Option[Option[Text]]", "not defined for"),
        ("Serialize", "pass", "at least one field"),
        ("Serialize", '@wire_name("")\n    key: Text', "nonempty column names"),
    ]:
        for expr in ("csv.serialize_header::[Item]()", "csv.serialize_row(item).is_ok()",
                     "csv.serialize([item]).is_ok()", "csv.typed_writer::[Item]()",
                     "csv.typed_writer_to::[Item](writer.Buffer())"):
            reject.write_text(f"""from std import csv, writer
@derive({derive})
struct Item:
    {fields}
function test(item: Item):
    val value = {expr}
""")
            result = subprocess.run([cli, "check", reject], capture_output=True, text=True, timeout=10)
            assert result.returncode == 1 and "E_DERIVE" in result.stderr and detail in result.stderr, result

    # Check both directions on a stream much larger than the live byte budget.
    raw = b'{"domain":"example.test","port":443,"enabled":true,"note":null}\n' * 50000
    expected_wire = b'domain,port,enabled,note\r\n' + b'example.test,443,true,""\r\n' * 50000
    data = raw
    for program, expected_bytes in ((example, expected_wire), (example.with_name("csv_sites.lsyn"), raw)):
        subprocess.run([cli, "build", "-O2", "--blob-live-bytes", "262144", program, app],
                       check=True, timeout=40)
        data = subprocess.run([app], input=data, capture_output=True, check=True, timeout=30).stdout
        assert data == expected_bytes
