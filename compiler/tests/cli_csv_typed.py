"""Checked CSV derivation in the interpreter, JIT and native binaries."""
import csv
import io
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixture = Path(__file__).parent / "fixtures/csv_typed.lsyn"
example = Path(__file__).resolve().parents[2] / "examples/protocol/csv_sites.lsyn"


def modes(source, app):
    subprocess.run([cli, "build", "-O2", source, app], check=True, timeout=60)
    return ([cli, "start", source], [cli, "start-jit", source], [app])


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "app"
    for cmd in modes(fixture, app):
        subprocess.run(cmd, check=True, timeout=40)

    rng = random.Random(919)
    expected = []
    data = io.StringIO(newline="")
    writer = csv.writer(data)
    writer.writerow(["note", "port", "enabled", "domain"])
    for i in range(250):
        note = rng.choice([None, "雪", 'a,"b"', "a\r\nb"])
        port = rng.randrange(1, 65536)
        enabled = rng.choice([True, False])
        host = f"site{i}.test"
        writer.writerow([note, port, str(enabled).lower(), host])
        expected.append(dict(domain=host, port=port, enabled=enabled, note=note))
    for cmd in modes(example, app):
        result = subprocess.run(cmd, input=data.getvalue().encode(), capture_output=True, check=True, timeout=30)
        assert [json.loads(row) for row in result.stdout.splitlines()] == expected
        for raw, error in [(b"port\n", b"MissingColumn"), (b"domain,id\n", b"UnknownColumn"),
                           (b"domain,port\nx,0", b"Constraint"), (b"domain,port\nx,65536", b"OutOfRange"),
                           (b"domain,enabled\nx,yes", b"Expected")]:
            result = subprocess.run(cmd, input=raw, capture_output=True, timeout=15)
            assert result.returncode == 1 and not result.stdout and error in result.stderr, result

    source = Path(work) / "reject.lsyn"
    for field in ("Bytes", "List[Int]", "Option[Option[Int]]", "Nested", "Option[Nested]", "Text"):
        derive = "@derive(Deserialize)" if field != "Text" else ""
        for expr in ('csv.typed_rows::[Item]()', 'csv.deserialize::[Item]("key").is_ok()',
                     'csv.from_row::[Item](row).is_ok()'):
            source.write_text(f'''from std import csv
@derive(Deserialize)
struct Nested:
    value: Text
{derive}
struct Item:
    key: {field}
function check(row: csv.NamedRow):
    val value = {expr}
''')
            out = subprocess.run([cli, "check", source], capture_output=True, text=True, timeout=10)
            detail = "not defined for" if derive else "requires @derive(Deserialize)"
            assert out.returncode == 1 and "E_DERIVE" in out.stderr and detail in out.stderr, out

    # Keep declaration and source positions distinct across multiple index pages.
    # An unexpected column takes priority over a simultaneously missing one.
    names = [f"field_{i}" for i in range(96)]
    wide = Path(work) / "wide.lsyn"
    declarations = "\n".join(f"    {name}: UInt[16]" for name in names)
    checks = "\n".join(f"assert row.{name} == {i}" for i, name in enumerate(names))
    order = list(range(len(names)))
    rng.shuffle(order)
    header = ",".join(names[i] for i in order)
    data = ",".join(str(i) for i in order)
    wrong = ",".join(names[i] for i in order[:-1]) + ",unexpected,another"
    wide.write_text(f'''from std import csv
@derive(StrictDeserialize)
struct Wide:
{declarations}

val row = csv.deserialize::[Wide]("{header}\\n{data}")?[0]
{checks}
val error = csv.TypedError::[Unit].Binding(csv.BindError.UnknownColumn("unexpected"))
assert csv.deserialize::[Wide]("{wrong}") == Err(error)
''')
    for cmd in modes(wide, app):
        subprocess.run(cmd, check=True, timeout=40)
