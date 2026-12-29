"""Compare complete document traversal with Python, including order and number spelling."""
from pathlib import Path
import json
import random
import subprocess
import sys
import tempfile


def number(raw):
    return ("number", raw)


def reject(_):
    raise ValueError()


def members(pairs):
    if len(dict(pairs)) != len(pairs):
        raise ValueError()
    return ("object", pairs)


def parse(text):
    item = json.loads(text, parse_int=number, parse_float=number, parse_constant=reject,
                      object_pairs_hook=members)
    json.dumps(item, ensure_ascii=False).encode()  # isolated surrogate escapes
    return item


def generate(rng, depth):
    if depth and rng.random() < 0.6:
        children = [generate(rng, depth - 1) for _ in range(rng.randrange(4))]
        if rng.randrange(2):
            return children
        return {f"{i}🌳": v for i, v in enumerate(children)}
    return rng.choice([None, True, False, "", "\0\n", "a\\b", "🐈", -1.5, 2**100])


def cases(seed):
    for line in ('null', 'true', 'false', '""', '[]', '{}', ' [1,2, {"a":[{}]}] ',
                 '{"":[true,null,"str"],"a":{"a":1},"z":[]}', '{"z":1,"a":-0}',
                 '[-0.00E-10,1e+99999,0.0,1000000000000000000000000000000001234]',
                 '["\\ud83c\\udf33","\\u0000"]', '["\\ud800"]', ' [0,]', '[1 2]', '{}{}',
                 '""x', ' tru', 'False', '[}', '{]', '{"a":1,}', '{"key" : }',
                 '', ' ', '.', '-', '+1', '.1', '00', '1.', '1e-', '1E', '1e+2.', 'NaN', 'Infinity',
                 '['*8 + '0' + ']'*8, json.dumps(list(range(127)))):
        yield line
    rng = random.Random(seed)
    for _ in range(60):
        line = json.dumps(generate(rng, 4), ensure_ascii=rng.choice([True, False]))
        yield line
        i = rng.randrange(len(line))
        yield line[:i]
        yield line[:i] + rng.choice(['"', ':', ',', '}', ']', '💎', '0', '\x00']) + line[i:]


cli = sys.argv[1]
seed = int(sys.argv[2]) if len(sys.argv) > 2 else 302
fixture = Path(__file__).parent / "fixtures" / "json_document.lsyn"
special = {
    '{"a":1,"\\u0061":2}': 'duplicate 7',
    '{"z":{},"z":[],"a":1,"a":2}': 'duplicate 8',
    '{"a":[{"":1,"":2}]}': 'duplicate 12',
    '['*9 + ']'*9: 'depth 8',
    '[0,' + '0,'*126 + '0]': 'nodes 255',
    '["猫",]': 'invalid 7',
}
lines = list(cases(seed)) + list(special)
payload = ("\n".join(lines)+"\n").encode()
options = ["--steps", "100000000"]
with tempfile.TemporaryDirectory() as work:
    binary = Path(work) / "document"
    subprocess.run([cli, "build", *options, fixture, binary], check=True, timeout=40)
    baseline = None
    for cmd in ([cli, "start", *options, fixture], [cli, "start-jit", *options, fixture], [binary]):
        p = subprocess.run(cmd, input=payload, capture_output=True, timeout=40)
        rows = p.stdout.decode().split("\n")
        if p.returncode or p.stderr or rows[-1] or len(rows) != len(lines)+1:
            raise AssertionError((cmd, seed, p.returncode, p.stderr, len(rows), len(lines)))
        for i, (line, row) in enumerate(zip(lines, rows)):
            if line in special:
                ok = row == special[line]
            else:
                try:
                    expected = parse(line)
                except ValueError:
                    ok = row.startswith("invalid ") and row[8:].isdigit() and int(row[8:]) <= len(line.encode())
                else:
                    try:
                        ok = parse(row) == expected
                    except ValueError:
                        ok = False
            if not ok:
                raise AssertionError((cmd, seed, i, line, row, special.get(line)))
        if baseline is not None:
            assert baseline == rows, (cmd, seed)
        baseline = rows
    print(f"{len(lines)} documents x 3 modes, seed={seed}")

# Depth exceeds the default language call stack. Parsing and rendering must both be iterative.
deep = fixture.with_name("json_deep.lsyn")
payload = b"".join(b"[" * n + b"0" + b"]" * n + b"\n" for n in (1500, 1501))
with tempfile.TemporaryDirectory() as work:
    binary = Path(work) / "deep"
    subprocess.run([cli, "build", *options, deep, binary], check=True, timeout=40)
    for cmd in ([cli, "start", *options, deep], [cli, "start-jit", *options, deep], [binary]):
        p = subprocess.run(cmd, input=payload, capture_output=True, timeout=40)
        assert not p.returncode and not p.stderr and p.stdout == b"ok\ndepth 1500\n", p

# Forged offsets would make every navigation method unsafe.
with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "invalid.lsyn"
    for body, code in (
        ("return json.Document([], 0)", "E_VISIBILITY"),
        ("return json.Document(doc.nodes, 99)", "E_VISIBILITY"),
    ):
        source.write_text("from std import json\nfunction make(doc: json.Document) -> json.Document:\n    " + body + "\n")
        p = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        assert p.returncode == 1 and code.encode() in p.stderr, p

# Typed projection, round trips, checked construction and explicit opt-in.
binding = fixture.with_name("json_binding.lsyn")
with tempfile.TemporaryDirectory() as work:
    binary = Path(work) / "binding"
    subprocess.run([cli, "build", binding, binary], check=True, timeout=40)
    for cmd in ([cli, "start", binding], [cli, "start-jit", binding], [binary]):
        p = subprocess.run(cmd, capture_output=True, timeout=40)
        assert not p.returncode and not p.stderr and not p.stdout, p

    source = Path(work) / "reject.lsyn"
    pointer = fixture.with_name("json_pointer.lsyn")
    app = Path(work) / "pointer"
    subprocess.run([cli, "build", "-O2", pointer, app], check=True, timeout=60)
    for cmd in ([cli, "start", pointer], [cli, "start-jit", pointer], [app]):
        subprocess.run(cmd, check=True, timeout=40)

    example = Path(__file__).resolve().parents[2] / "examples/protocol/select_json.lsyn"
    subprocess.run([cli, "build", "-O2", example, app], check=True, timeout=60)
    rng = random.Random(907)
    for key in ["", "/", "~", "~1", "00", "1", "雪", "%2F", "a/b~c", "a b", "é", "e\u0301"]:
        path = "/" + key.replace("~", "~0").replace("/", "~1") + "/1/"
        values = [generate(rng, 4) for _ in range(25)]
        wire = "\n".join(json.dumps({key: [0, {"": value}]}) + "\n{}" for value in values)
        out = subprocess.run([app, path], input=wire.encode(), capture_output=True, check=True, timeout=10)
        assert [parse(line) for line in out.stdout.decode().split("\n")[:-1]] == [parse(json.dumps(v)) for v in values]
    nested = b"[" * 1500 + b"1e400" + b"]" * 1500
    out = subprocess.run([app, "/0" * 1500], input=nested, capture_output=True, check=True, timeout=15)
    assert out.stdout == b"1e400\n"
    out = subprocess.run([app, "/absent/~2"], input=b"{}", capture_output=True, timeout=10)
    assert out.returncode == 1 and not out.stdout and b"InvalidEscape" in out.stderr, out

    diagnostics = fixture.with_name("json_diagnostic.lsyn")
    app = Path(work) / "diagnostics"
    subprocess.run([cli, "build", "-O2", diagnostics, app], check=True, timeout=60)
    for cmd in ([cli, "start", diagnostics], [cli, "start-jit", diagnostics], [app]):
        subprocess.run(cmd, check=True, timeout=40)

    example = Path(__file__).resolve().parents[2] / "examples/protocol/check_sites.lsyn"
    app = Path(work) / "check_sites"
    subprocess.run([cli, "build", "-O2", example, app], check=True, timeout=60)
    rows = ['{"sites":[]}', '!', '{}', 'null']
    issues = [(2, 1, None), (3, 1, "/sites"), (4, 1, "")]
    for index in (0, 1, 2, 10, 123):
        sites = [{"host": "🌳я", "port": 80}] * index + [{"host": "dev", "port": 65536}]
        rows.append(json.dumps({"sites": sites}, ensure_ascii=False))
        issues.append((len(rows), rows[-1].index("65536") + 1, f"/sites/{index}/port"))
    out = subprocess.run([app], input="\n".join(rows).encode(), capture_output=True, check=True, timeout=10)
    assert [json.loads(row) for row in out.stdout.splitlines()] == [
        {"line": line, "column": col, "path": path} for line, col, path in issues
    ], out

    mixed = b'{"sites":[]}\r\n"\xff"\n{}\n{"sites":[{"host":"ok"}]}\n!'
    for cmd in ([cli, "start", example], [cli, "start-jit", example], [app]):
        out = subprocess.run(cmd, input=mixed, capture_output=True, check=True, timeout=30)
        assert [json.loads(row) for row in out.stdout.splitlines()] == [
            {"line": 2, "invalid_utf8_at": 1},
            {"line": 3, "column": 1, "path": "/sites"},
            {"line": 5, "column": 1, "path": None},
        ], out

    reject = Path(work) / "unchecked.lsyn"
    for method, pattern in (("read_checked", "item"), ("read_checked", "case Ok(item)"),
                            ("read_recovering", "item"), ("read_recovering", "case Ok(item)")):
        reject.write_text(f"""from std import json, reader
var source = reader.ChunkInput([b"!"])
var rows = json.lines::[Int]()
for {pattern} from rows.{method}(inout source)?:
    pass
""")
        out = subprocess.run([cli, "check", reject], capture_output=True, timeout=10)
        assert out.returncode == 1 and b"E_MUST_USE" in out.stderr, out

    subtree = fixture.with_name("json_subtree.lsyn")
    app = Path(work) / "subtree"
    subprocess.run([cli, "build", "-O2", subtree, app], check=True, timeout=60)
    for cmd in ([cli, "start", subtree], [cli, "start-jit", subtree], [app]):
        subprocess.run(cmd, check=True, timeout=40)

    example = Path(__file__).resolve().parents[2] / "examples/protocol/read_json_payloads.lsyn"
    subprocess.run([cli, "build", "-O2", example, app], check=True, timeout=60)
    rng = random.Random(906)
    values = [generate(rng, 6) for _ in range(120)]
    wire = "\n".join(json.dumps({"prefix": "omit", "id": i, "payload": v, "suffix": [i]})
                     for i, v in enumerate(values))
    answer = subprocess.run([app], input=wire.encode(), capture_output=True, check=True, timeout=30)
    assert [parse(line) for line in answer.stdout.decode().split("\n")[:-1]] == [parse(json.dumps(v)) for v in values]

    mapping = fixture.with_name("json_map.lsyn")
    app = Path(work) / "mapping"
    subprocess.run([cli, "build", "-O2", mapping, app], check=True, timeout=60)
    for cmd in ([cli, "start", mapping], [cli, "start-jit", mapping], [app]):
        subprocess.run(cmd, check=True, timeout=40)

    example = Path(__file__).resolve().parents[2] / "examples/protocol/sort_json_keys.lsyn"
    subprocess.run([cli, "build", "-O2", example, app], check=True, timeout=60)
    rng = random.Random(905)
    rows = [{f"k{i:05}": i for i in reversed(range(2048))}, {}]
    for _ in range(100):
        keys = rng.sample(["", "\x00", "\t", "a", "A", "🙂", "雪", "\\", '"', "é", "e\u0301"], rng.randrange(12))
        rows.append({k: rng.choice([None, 42, -7, 2**80]) for k in keys})
    wire = "\n".join(json.dumps(row, ensure_ascii=i % 2 == 0) for i, row in enumerate(rows))
    answer = subprocess.run([app], input=wire.encode(), capture_output=True, check=True, timeout=30)
    actual = [json.loads(line, object_pairs_hook=list) for line in answer.stdout.splitlines()]
    assert actual == [sorted(row.items()) for row in rows]

    for target, reason in (("Map[Int, Text]", "keys must be Text"),
                           ("Map[Text, Map[Bool, Int]]", "keys must be Text"),
                           ("Map[Text, Bytes]", "not defined for Bytes")):
        for expr in ("json.encode(value)", f"json.deserialize::[{target}](raw)"):
            source.write_text(f"""from std import json
from std.collections import Map
function probe(value: {target}, raw: Text):
    ignore {expr}
""")
            p = subprocess.run([cli, "check", source], capture_output=True, text=True, timeout=10)
            assert p.returncode == 1 and "E_DERIVE" in p.stderr and reason in p.stderr, p

    for traits, payload, body, expected in (
        ("Serialize", "Text", "json.deserialize_detailed::[Item](raw)", "requires @derive(Deserialize)"),
        ("Serialize", "Text", "json.deserialize::[Item](raw, 1, 2)", "requires @derive(Deserialize)"),
        ("Deserialize", "Text", "json.encode(item)", "requires @derive(Serialize)"),
        ("Deserialize", "List[Bytes]", "json.deserialize::[Item](raw, 1, 2)", "not defined for Bytes"),
        ("Serialize", "Text", "json.read_array::[Item](raw)", "requires @derive(Deserialize)"),
        ("Serialize", "Text", "json.read_array_stdin::[Item]()", "requires @derive(Deserialize)"),
        ("Serialize", "Text", "json.read_array_bytes::[Item](raw.encode_utf8())", "requires @derive(Deserialize)"),
        ("Deserialize", "List[Bytes]", "json.read_array_bytes::[Item](raw.encode_utf8())", "not defined for Bytes"),
        ("Serialize", "Text", "json.deserialize_bytes_detailed::[Item](raw.encode_utf8())", "requires @derive(Deserialize)"),
        ("Serialize", "Text", "json.deserialize_bytes::[Item](raw.encode_utf8(), 1, 2)", "requires @derive(Deserialize)"),
        ("Deserialize", "Text", "json.encode_bytes(item)", "requires @derive(Serialize)"),
        ("Deserialize", "List[Bytes]", "json.deserialize_bytes::[Item](raw.encode_utf8(), 1, 2)", "not defined for Bytes"),
        ("Serialize", "List[Bytes]", "json.encode_bytes(item)", "not defined for Bytes"),
        ("Deserialize, Deserialize", "Text", "json.encode(item)", "duplicate @derive"),
        ("StrictDeserialize, StrictDeserialize", "Text", "json.encode(item)", "duplicate @derive"),
        ("Deserialize, StrictDeserialize", "Text", "json.encode(item)", "choose either"),
        ("StrictDeserialize, Deserialize", "Text", "json.encode(item)", "choose either"),
    ):
        source.write_text(f"""from std import json
@derive({traits})
struct Item:
    value: {payload}
function test_item(raw: Text, item: Item):
    ignore {body}
""")
        p = subprocess.run([cli, "check", source], capture_output=True, text=True, timeout=10)
        assert p.returncode == 1 and "E_DERIVE" in p.stderr and expected in p.stderr, p
        assert "reject.lsyn:" in p.stderr, p
        if "_bytes" in body:
            assert f"reject.lsyn:{4 if payload == 'List[Bytes]' else 6}:" in p.stderr, p

# Same schema shape and expression, different wire name. Reload must discard
# both the specialized HIR and any cached JIT code for the old mapping.
with tempfile.TemporaryDirectory() as work:
    model = Path(work) / "model.lsyn"
    schema = """module model
@derive(Serialize, Deserialize)
public struct Item:
    @wire_name("a")
    value: Int
"""
    expr = 'json.deserialize::[Item]("{\\"a\\":1,\\"b\\":2}", 1, 3).map(x => x.value).recover(_ => 0)\n'
    byte_expr = ('json.deserialize_bytes::[Item]("{\\"a\\":1,\\"b\\":2}".encode_utf8(), 1, 3)'
                 '.map(x => json.encode_bytes(x).recover(_ => b"")).recover(_ => b"")\n')
    model.write_text(schema)
    with subprocess.Popen([cli, "repl", "--jit", "--root", work], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        proc.stdin.write("from model import Item\nfrom std import json\n" + (expr + byte_expr) * 2)
        proc.stdin.flush()
        assert [proc.stdout.readline() for _ in range(4)] == ["1\n", 'b"{\\"a\\":1}"\n'] * 2
        model.write_text(schema.replace("Deserialize", "StrictDeserialize"))
        proc.stdin.write(":reload\n" + expr + byte_expr)
        proc.stdin.flush()
        assert [proc.stdout.readline() for _ in range(2)] == ["0\n", 'b""\n']
        model.write_text(schema.replace('"a"', '"b"'))
        out, err = proc.communicate(":reload\n" + expr + byte_expr, timeout=15)
        assert not proc.returncode and out == '2\nb"{\\"b\\":2}"\n' and not err, (out, err)

# A changed initializer must invalidate the generated default branch, even
# when the public field types and wire names stay identical across reloads.
with tempfile.TemporaryDirectory() as work:
    model = Path(work) / "model.lsyn"
    schema = """module model
@derive(StrictDeserialize)
public struct Item[T]:
    first: T
    second: T = first
    count: IntDEFAULT
"""
    expr = 'json.deserialize::[Item[Text]]("{\\"first\\":\\"x\\"}").map(x => x.count).recover(_ => -1)\n'
    model.write_text(schema.replace("DEFAULT", ""))
    with subprocess.Popen([cli, "repl", "--jit", "--root", work], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        proc.stdin.write("from model import Item\nfrom std import json\n" + expr)
        proc.stdin.flush()
        assert proc.stdout.readline() == "-1\n"
        for default, expected in [(" = 7", "7"), (" = 11", "11"), ("", "-1")]:
            model.write_text(schema.replace("DEFAULT", default))
            proc.stdin.write(":reload\n" + expr)
            proc.stdin.flush()
            assert proc.stdout.readline() == expected + "\n"
        out, err = proc.communicate(timeout=15)
        assert not proc.returncode and not out and not err, (out, err)
