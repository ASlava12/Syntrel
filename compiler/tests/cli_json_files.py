"""Typed JSON file round trips with a separate directory for each backend."""
import json
import random
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve().parent / "fixtures" / "json_files.lsyn"
with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "app"
    subprocess.run([cli, "build", source, app], check=True, timeout=60)
    for i, command in enumerate(([cli, "start", source], [cli, "start-jit", source], [app])):
        root = Path(work) / str(i)
        root.mkdir()
        path = root / "люди.json"
        path.write_text('{"name":"李"}', encoding="utf-8")
        (root / "invalid").write_bytes(b"x\xff")
        (root / "empty").write_text("{}")
        (root / "bad").write_text('{"name":""}')
        subprocess.run(command, cwd=root, check=True, timeout=30)
        assert json.loads(path.read_bytes()) == [{"name": "李", "email": None}]
        assert (root / "number").read_bytes() == b"23"
        assert {file.name for file in root.iterdir()} == {"люди.json", "invalid", "empty", "bad", "number"}

    for result, call in (("Int, json.ReadError", "json.read_file(path)"),
                         ("List[Int], json.ReadError", "json.read_array_stdin::[Int]()"),
                         ("Unit, json.WriteError", "json.write_file(path, 42)")):
        pure = Path(work) / "pure.lsyn"
        pure.write_text(f"""from std import json
function use_file(path: Text) -> Result[{result}]:
    effects []
    return {call}
""")
        p = subprocess.run([cli, "check", pure], capture_output=True, text=True, timeout=15)
        assert p.returncode == 1 and "error[E_EFFECT]" in p.stderr and "'io'" in p.stderr, p

    for target in ("array_writer()", "array_writer_to(writer.Buffer())"):
        pure.write_text(f"""from std import json, writer
function pack() -> Result[Unit]:
    effects []
    var output = json.{target}
    output.write(1)?
    output.finish()?
    return Ok(())
""")
        p = subprocess.run([cli, "check", pure], capture_output=True, text=True, timeout=15)
        if target == "array_writer()":
            assert p.returncode == 1 and "error[E_EFFECT]" in p.stderr and "'io'" in p.stderr, p
        else:
            assert p.returncode == 0, p

    array = source.with_name("json_array.lsyn")
    array_app = Path(work) / "array"
    subprocess.run([cli, "build", array, array_app], check=True, timeout=60)
    for command in ([cli, "start", array], [cli, "start-jit", array], [array_app]):
        subprocess.run(command, cwd=work, check=True, timeout=30)

    # Only the result and a single item's document need to fit together.
    small = Path(work) / "small.lsyn"
    data = json.dumps([dict(key=f"k{i:03}", value=f"v{i}") for i in range(64)], separators=(",", ":"))
    small.write_text(f"""from std import json
@derive(StrictDeserialize)
struct Item:
    key: Text
    value: Text
val rows = json.read_array_bytes::[Item](b{json.dumps(data)})?
assert rows.length() == 64
assert rows[63] == Item("k063", "v63")
""")
    limits = ["--list-live-bytes", "32768"]
    subprocess.run([cli, "build", *limits, small, array_app], check=True, timeout=60)
    for command in ([cli, "start", *limits, small], [cli, "start-jit", *limits, small], [array_app]):
        subprocess.run(command, cwd=work, check=True, timeout=30)

    # Compare cursor and whole-document binding for valid arrays, truncations,
    # dropped characters and inserted delimiters. Error order may differ.
    compare = source.with_name("json_array_compare.lsyn")
    diff_app = Path(work) / "compare"
    subprocess.run([cli, "build", compare, diff_app], check=True, timeout=60)
    rng = random.Random(524)
    cases = []
    for _ in range(2500):
        raw = json.dumps([rng.choice([rng.randrange(-1000, 1000), None]) for _ in range(rng.randrange(10))])
        k = rng.randrange(len(raw))
        cases.extend([raw, raw[:k] + raw[k + 1:], raw[:k] + rng.choice(',[]"! 012x') + raw[k:], raw[:k]])
    subprocess.run([diff_app], input=("\n".join(cases) + "\n").encode(), cwd=work, check=True, timeout=30)

    groups = source.with_name("json_groups.lsyn")
    group_app = Path(work) / "groups"
    subprocess.run([cli, "build", groups, group_app], check=True, timeout=60)
    for command in ([cli, "start", groups], [cli, "start-jit", groups], [group_app]):
        subprocess.run(command, cwd=work, check=True, timeout=30)

    # Metadata may appear on either side of the streamed array. Compare
    # successful records and rejection against the complete typed binding.
    compare = source.with_name("json_group_compare.lsyn")
    diff_app = Path(work) / "compare_groups"
    subprocess.run([cli, "build", compare, diff_app], check=True, timeout=60)
    rng = random.Random(526)
    cases = ['[{"id":"x","rows":[1],"rows":[]}]', '[{"rows":[],"id":"x","id":"y"}]',
             '[{"rows":[1],"id":"x","unknown":0}]', '[{"rows":[1,],"id":"x"}]']
    for _ in range(500):
        records = []
        for j in range(rng.randrange(1, 4)):
            fields = [("id", "雪" + str(j)), ("extra", [2, 3])]
            if rng.randrange(4):
                fields.append(("rows", rng.choice([None, [], [None, 42, -7]])))
            rng.shuffle(fields)
            records.append(dict(fields))
        raw = json.dumps(records, ensure_ascii=rng.choice([True, False]))
        k = rng.randrange(len(raw))
        cases.extend([raw, raw[:k] + raw[k + 1:], raw[:k] + rng.choice(',[]"!: }{012x') + raw[k:], raw[:k]])
    subprocess.run([diff_app], input=("\n".join(cases) + "\n").encode(), cwd=work, check=True, timeout=45)

    streamed = source.with_name("json_array_stream.lsyn")
    stream_app = Path(work) / "array_stream"
    subprocess.run([cli, "build", "-O2", streamed, stream_app], check=True, timeout=60)
    for command in ([cli, "start", streamed], [cli, "start-jit", streamed], [stream_app]):
        subprocess.run(command, cwd=work, check=True, timeout=60)

    compare = source.with_name("json_array_stream_compare.lsyn")
    subprocess.run([cli, "build", compare, diff_app], check=True, timeout=60)
    rng = random.Random(901)
    corpus = ["", "[]", "[,]", "[{}]", "[]x", '[{"id":"a","id":"b","values":[]}]']
    for _ in range(120):
        rows = [{"id": rng.choice(['雪', ',[]}"\\', 'x\n', '☀']),
                 "values": [rng.choice([None, 42, -7]) for _ in range(rng.randrange(5))]}
                for _ in range(rng.randrange(4))]
        raw = json.dumps(rows, ensure_ascii=rng.choice([True, False]))
        k = rng.randrange(len(raw))
        corpus.extend([raw, raw[:k], raw[:k] + raw[k + 1:], raw[:k] + rng.choice('[]{},"\\') + raw[k:]])
    subprocess.run([diff_app], input=("\n".join(corpus) + "\n").encode(), check=True, timeout=45)

    example = source.parents[3] / "examples/protocol/read_json_array.lsyn"
    subprocess.run([cli, "build", "-O2", example, stream_app], check=True, timeout=60)
    data = b"[" + b",".join([b'{"value":1}'] * 10000) + b"]"
    result = subprocess.run([stream_app], input=data, capture_output=True, check=True, timeout=15)
    assert result.stdout == b"10000\n"
    for bad in (data[:-1], data + b"x", b'[{"value":1},]'):
        result = subprocess.run([stream_app], input=bad, capture_output=True, timeout=15)
        assert result.returncode == 1 and not result.stdout and b"Invalid" in result.stderr, result

    for name in ("json_array_writer", "buffered_writer", "json_generated_writer"):
        writing = source.with_name(name + ".lsyn")
        writer_app = Path(work) / name
        subprocess.run([cli, "build", "-O2", writing, writer_app], check=True, timeout=60)
        for command in ([cli, "start", writing], [cli, "start-jit", writing], [writer_app]):
            subprocess.run(command, cwd=work, check=True, timeout=45)

    pack = source.parents[3] / "examples/protocol/pack_json_lines.lsyn"
    subprocess.run([cli, "build", "-O2", pack, writer_app], check=True, timeout=60)
    for count in (0, 1, 10000):
        expected = [{"value": i} for i in range(count)]
        data = "\r\n".join(map(json.dumps, expected)).encode()
        out = subprocess.run([writer_app], input=data, capture_output=True, check=True, timeout=15)
        assert json.loads(out.stdout) == expected
    for data, prefix in [(b"!", b""), (b'{"value":7}\n!', b'[{"value":7}')]:
        out = subprocess.run([writer_app], input=data, capture_output=True, timeout=15)
        assert out.returncode == 1 and out.stdout == prefix and b"Invalid" in out.stderr, out

    batched = Path(work) / "batched.lsyn"
    batched.write_text(pack.read_text().replace("json.array_writer()", "json.array_writer(buffer_bytes = 1024)"))
    subprocess.run([cli, "build", "-O2", batched, writer_app], check=True, timeout=60)
    out = subprocess.run([writer_app], input=b'{"value":7}\n!', capture_output=True, timeout=15)
    assert out.returncode == 1 and not out.stdout and b"Invalid" in out.stderr, out
    many = b'{"value":1}\n' * 10000
    out = subprocess.run([writer_app], input=many, capture_output=True, check=True, timeout=15)
    assert json.loads(out.stdout) == [{"value": 1}] * 10000

    lines = source.with_name("json_lines.lsyn")
    row_app = Path(work) / "rows"
    subprocess.run([cli, "build", lines, row_app], check=True, timeout=60)
    (Path(work) / "lines").write_bytes('null\r\n\n  !\nplain\n"雪"\n17'.encode())
    (Path(work) / "long").write_bytes(b"12345\n")
    for command in ([cli, "start", lines], [cli, "start-jit", lines], [row_app]):
        subprocess.run(command, cwd=work, input=b"1234\nx\xff\n12345\n", check=True, timeout=30)

    typed = source.with_name("json_chunks.lsyn")
    typed_app = Path(work) / "typed"
    subprocess.run([cli, "build", "-O2", typed, typed_app], check=True, timeout=60)
    for command in ([cli, "start", typed], [cli, "start-jit", typed], [typed_app]):
        subprocess.run(command, cwd=work, check=True, timeout=30)

    example = source.parents[3] / "examples/protocol/read_json_lines.lsyn"
    stream = Path(work) / "stream"
    subprocess.run([cli, "build", example, stream], check=True, timeout=60)
    first = b'{"value":7}\r\n'
    result = subprocess.run([stream], input=first + b'{"value":-2}', capture_output=True, check=True, timeout=15)
    assert result.stdout == b"7\n-2\n"
    result = subprocess.run([stream], input=first + b'!\n', capture_output=True, timeout=15)
    assert result.returncode == 1 and result.stdout == b"7\n" and b"Invalid" in result.stderr, result

    chunks = Path(work) / "chunks.lsyn"
    chunks.write_text("""from std import json
with val chunks = stdin.chunks(4):
    val number: Option[Int] = json.read_line(inout chunks)?
""")
    p = subprocess.run([cli, "check", chunks], capture_output=True, text=True, timeout=15)
    assert p.returncode == 1 and "error[E_INTERFACE]" in p.stderr and "Result[Text, FileError]" in p.stderr, p

    # The in-memory Feed is pure, but a Reader still requires the io effect.
    effect = Path(work) / "effect.lsyn"
    effect.write_text("""from std import json
function read(inout rows: Reader[Text]) -> Result[Option[Int], json.ReadError]:
    effects [mutate]
    return json.read_line(inout rows)
""")
    p = subprocess.run([cli, "check", effect], capture_output=True, text=True, timeout=15)
    assert p.returncode == 1 and "error[E_EFFECT]" in p.stderr and "'io'" in p.stderr, p

    writer = Path(work) / "writer.lsyn"
    writer.write_text(r'''from std import json
assert json.write_line(0.0 / 0.0) == Err(json.LineWriteError.Encoding(json.JsonError.NonFinite))
json.write_line("row\n雪")?
json.write_line([1, 2])?
''')
    writer_app = Path(work) / "writer"
    subprocess.run([cli, "build", writer, writer_app], check=True, timeout=60)
    for command in ([cli, "start", writer], [cli, "start-jit", writer], [writer_app]):
        p = subprocess.run(command, capture_output=True, check=True, timeout=30)
        assert not p.stderr and p.stdout.endswith(b"\n"), p
        assert list(map(json.loads, p.stdout.splitlines())) == ["row\n雪", [1, 2]], p

    stdin = Path(work) / "stdin.lsyn"
    stdin.write_text("""from std import json
@derive(StrictDeserialize)
struct Record:
    x: Text
match json.read_stdin::[Record](max_bytes = 70000):
    case Ok(row):
        stdout.write_line(f"{row.x.scalar_length()}")?
    case Err(json.ReadError.File(FileError.TooLarge)):
        stdout.write_line("size")?
    case Err(json.ReadError.File(FileError.InvalidUtf8(i))):
        stdout.write_line(f"utf8 {i}")?
    case Err(json.ReadError.Binding(json.BindError.UnknownField(key, i))):
        stdout.write_line(f"{key} {i}")?
    case Err(json.ReadError.Binding(json.BindError.Syntax(_))):
        stdout.write_line("syntax")?
    case _:
        assert false
""")
    stdin_app = Path(work) / "stdin_app"
    subprocess.run([cli, "build", stdin, stdin_app], check=True, timeout=60)
    exact = b'{"x":"' + b'a' * 69992 + b'"}'
    for command in ([cli, "start", stdin], [cli, "start-jit", stdin], [stdin_app]):
        for raw, expected in [(b"", "syntax"), (b'{"x":"x"}\n{}', "syntax"),
                              (b'{\n "x": "hello"\n}', "5"), (b'{"extra":1}', "extra 1"),
                              (b"\n\xff", "utf8 1"), (exact, "69992"), (exact + b" ", "size")]:
            p = subprocess.run(command, input=raw, capture_output=True, timeout=30)
            assert (p.returncode, p.stdout, p.stderr) == (0, (expected + "\n").encode(), b""), p

    array_input = Path(work) / "array_stdin.lsyn"
    array_input.write_text("""from std import json
match json.read_array_stdin::[Text](max_bytes = 8, max_depth = 1, max_nodes = 2):
    case Ok(items):
        json.write_line(items)?
    case Err(json.ReadError.File(FileError.TooLarge)):
        stdout.write_line("size")?
    case Err(json.ReadError.File(FileError.InvalidUtf8(i))):
        stdout.write_line(f"utf8 {i}")?
    case Err(json.ReadError.Binding(json.BindError.Syntax(json.ParseError.NodeLimit(i)))):
        stdout.write_line(f"nodes {i}")?
    case Err(json.ReadError.Binding(json.BindError.Syntax(json.ParseError.DepthLimit(i)))):
        stdout.write_line(f"depth {i}")?
    case Err(_):
        stdout.write_line("invalid")?
""")
    array_bin = Path(work) / "array_stdin"
    subprocess.run([cli, "build", array_input, array_bin], check=True, timeout=60)
    exact = '["雪"]\n'.encode()
    for command in ([cli, "start", array_input], [cli, "start-jit", array_input], [array_bin]):
        for raw, expected in [(exact, exact), (exact + b" ", b"size\n"), (b"[\n]", b"[]\n"),
                              (b'[1]\xff', b"utf8 3\n"), (b'["",""]', b"nodes 4\n"),
                              (b"[[]]", b"depth 1\n"), (b'["x"]x', b"invalid\n")]:
            p = subprocess.run(command, input=raw, capture_output=True, timeout=30)
            assert (p.returncode, p.stdout, p.stderr) == (0, expected, b""), p
