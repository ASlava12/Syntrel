"""Line framing, UTF-8 boundaries and reader hand-off in all process modes."""
from pathlib import Path
import os
import select
import subprocess
import sys
import tempfile


def commands(source, *opts):
    binary = root / source.stem
    subprocess.run([cli, "build", *opts, source, binary], check=True, timeout=30)
    return [[cli, mode, *opts, source] for mode in ("start", "start-jit")] + [[binary]]


def check(command, data, expected, code=0, error=b""):
    result = subprocess.run(command, input=data, capture_output=True, timeout=15)
    if (result.returncode, result.stdout, result.stderr) != (code, expected, error):
        raise AssertionError((command, result.returncode, result.stdout[:100], result.stderr[:300]))


def check_open_pipe(command, payload):
    read_fd, write_fd = os.pipe()
    with os.fdopen(read_fd, "rb") as source, os.fdopen(write_fd, "wb", buffering=0) as sink:
        sink.write(payload)
        p = subprocess.run(command, stdin=source, capture_output=True, timeout=10)
        assert (p.returncode, p.stdout, p.stderr) == (0, b"", b""), p


def resume(command):
    first = "header\na🌳\r\npart".encode()
    reader, writer = os.pipe()
    with os.fdopen(reader, "rb") as source, os.fdopen(writer, "wb", buffering=0) as sink:
        sink.write(first)
        p = subprocess.Popen(command, stdin=source, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            if not select.select([p.stderr], [], [], 5)[0] or p.stderr.readline() != b"retry\n":
                raise AssertionError(("missing timeout", command))
            sink.write(b"ial\n")
            sink.close()
            out, err = p.communicate(timeout=6)
            if p.returncode or out != b"partial\n" or err:
                raise AssertionError((command, p.returncode, out, err))
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


cli, example = sys.argv[1], Path(sys.argv[2])
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    path = root / "input.txt"
    full = commands(example)
    for payload in [b"", b"\n", b"a\r\n\n\x00\rb\nlast\r", b"\r\n"*500,
                    b"x"*16383+b"\r\n"+b"y"*16382+"🌳\n終".encode()]:
        parts = payload.split(b"\n")
        lines = [p.removesuffix(b"\r") for p in parts[:-1]]
        if parts[-1]:
            lines.append(parts[-1])
        out = b"".join(str(i).encode()+b" "+line+b"\n" for i, line in enumerate(lines, 1))
        path.write_bytes(payload)
        for command in full:
            check(command, payload, out)
            check([*command, path], b"", out)
    for bad in (b"\xff", b"\xf0\x9f"):
        payload = b"ok\r\nabc"+bad+b"\nlater"
        path.write_bytes(payload)
        for command in full:
            for cmd in (command, [*command, path]):
                check(cmd, payload, b"1 ok\n", 1, b"Invalid UTF-8 at byte 7\n")
    for command in commands(example, "--blob-bytes", "64"):
        check(command, b"x"*64+b"\r\n", b"1 "+b"x"*64+b"\n")
        check(command, b"x"*65+b"\n", b"", 1, b"Line 1 is too long\n")
    fixture = Path(__file__).parent / "fixtures" / "line_resume.lsyn"
    budget = len("header\na🌳\r\npartial\n".encode())
    for command in commands(fixture, "--file-io-bytes", str(budget)):
        resume(command)
    # A full batch must return while the producer is still connected and
    # idle. A lookahead for a third line would wait forever on this pipe.
    batch = root / "batch.lsyn"
    batch.write_text("""from std import reader
val (items, errors) = with val rows = stdin.lines():
    reader.partition_batch(inout rows, 2, start = 1)
assert items == [(1, "one"), (2, "two")] and errors.is_empty()
""")
    for command in commands(batch):
        check_open_pipe(command, b"one\ntwo\n")
    search = root / "search.lsyn"
    search.write_text("""from std import reader
function project(line: Text) -> Option[Int]:
    if line == "two":
        return Some(2)
    return None

with val rows = stdin.lines():
    assert reader.find(inout rows, line => line == "one") == Ok(Some("one"))
    assert reader.find_map(inout rows, project) == Ok(Some(2))
""")
    for command in commands(search):
        check_open_pipe(command, b"skip\none\nskip\ntwo\n")
        check(command, b"skip\none\nskip\ntwo\n\xff", b"")
    indexed = root / "indexed.lsyn"
    indexed.write_text("""from std import reader
with val rows = stdin.lines():
    assert reader.find_indexed(inout rows, line => line == "hit", start = 1) == Ok(Some((3, "hit")))
    assert reader.read(inout rows) == Ok(Some("next"))
    assert reader.find_indexed(inout rows, line => true) == Ok(Some((0, "last")))
""")
    for command in commands(indexed, "--list-elements", "1"):
        check_open_pipe(command, b"skip\n\nhit\r\nnext\nlast\n")
        check(command, b"skip\n\nhit\r\nnext\nlast\n\xff", b"")
    projected = root / "projected.lsyn"
    projected.write_text("""from std import reader, numbers
with val rows = stdin.lines():
    assert reader.find_map_indexed(inout rows, s => numbers.parse_int(s).ok(), start = 5) == Ok(Some((7, -42)))
    assert reader.read(inout rows) == Ok(Some("next"))
    assert reader.find_map_indexed(inout rows, s => numbers.parse_int(s).ok()) == Ok(Some((0, 7)))
""")
    for command in commands(projected, "--list-elements", "1"):
        check_open_pipe(command, b"skip\n\n-42\r\nnext\n7\n")
        check(command, b"skip\n\n-42\r\nnext\n7\n\xff", b"")
    repeated = root / "repeated.lsyn"
    repeated.write_text("""from std import reader, numbers
with val rows = stdin.lines():
    with val numbered = enumerate(inout rows, start = 1):
        assert reader.find_numbered(inout numbered, line => line == "data") == Ok(Some((2, "data")))
        assert reader.find_map_numbered(inout numbered, s => numbers.parse_int(s).ok()) == Ok(Some((4, 42)))
        assert reader.find_map_numbered(inout numbered, s => numbers.parse_int(s).ok()) == Ok(Some((6, -7)))
        assert reader.find_numbered(inout numbered, line => line == "end") == Ok(Some((7, "end")))
""")
    for command in commands(repeated, "--list-elements", "1"):
        check_open_pipe(command, b"0\ndata\r\nno\n42\n\n-7\nend\n")
        check(command, b"0\ndata\nno\n42\n\n-7\nend\n\xff", b"")
    maximum = root / "maximum.lsyn"
    maximum.write_text("""from std import reader
with val rows = stdin.lines():
    assert reader.find_indexed(inout rows, line => false, start = ~0) == Ok(None)
""")
    for command in commands(maximum):
        check(command, b"one\n", b"")
        p = subprocess.run(command, input=b"one\ntwo\n", capture_output=True, timeout=10)
        assert p.returncode == 1 and b"E_OVERFLOW" in p.stderr, p
    ahead = root / "ahead.lsyn"
    ahead.write_text("""from std import reader
with val rows = stdin.lines():
    var cursor = reader.lookahead(inout rows)
    assert cursor.read_while(inout rows, line => line != "#") == Ok(["a", ""])
    assert cursor.peek(inout rows) == Ok(Some("#"))
    assert cursor.peek(inout rows) == Ok(Some("#"))
    assert cursor.read(inout rows) == Ok(Some("#"))
    assert cursor.read_while(inout rows, line => true, count = 2) == Ok(["b", "c"])
""")
    for command in commands(ahead, "--list-elements", "2"):
        check_open_pipe(command, b"a\r\n\n#\nb\nc\n")
        check(command, b"a\r\n\n#\nb\nc\n\xff", b"")
    runs = root / "runs.lsyn"
    runs.write_text("""from std import reader
with val rows = stdin.lines():
    var cursor = reader.lookahead(inout rows)
    assert cursor.read_run_by(inout rows, s => s.is_empty(), count = 2) == Ok(Some((false, 2)))
    assert cursor.read_run_by(inout rows, s => s.is_empty()) == Ok(Some((false, 2)))
    assert cursor.peek(inout rows) == Ok(Some(""))
    assert cursor.read_run(inout rows) == Ok(Some(("", 1)))
    assert cursor.peek(inout rows) == Ok(Some("x"))
    assert cursor.read_run(inout rows, count = 2) == Ok(Some(("x", 2)))
""")
    for command in commands(runs, "--list-elements", "1"):
        check_open_pipe(command, b"1\n2\na\r\nb\n\nx\nx\n")
        check(command, b"1\n2\na\r\nb\n\nx\nx\n\xff", b"")
    # Do not advance the batch index until another actual item arrives.
    batch.write_text("""from std import reader
var cursor = reader.batches(1, start = 18446744073709551615)
with val rows = stdin.lines():
    while case Some((items, errors)) = cursor.read(inout rows):
        assert errors.is_empty()
        assert items == [(18446744073709551615, "last")]
""")
    for command in commands(batch):
        check(command, b"last", b"")
        p = subprocess.run(command, input=b"last\nextra", capture_output=True, timeout=10)
        assert p.returncode == 1 and b"E_OVERFLOW" in p.stderr, p
    broken = root / "bad.lsyn"
    for expr in ['stdin.lines(1)', 'stdin.lines(size = 1)', 'files.lines()', 'files.lines("a", 1)']:
        broken.write_text(f'function test() -> Int:\n    for item in {expr}:\n        ignore item\n    return 0\n')
        p = subprocess.run([cli, "check", broken], capture_output=True, timeout=10)
        if p.returncode == 0 or b"E_ARGUMENT" not in p.stderr:
            raise AssertionError((expr, p.stderr))

    # The per-reader limit counts UTF-8 bytes before the terminator. It can
    # be stricter than the global blob budget and can also allow empty lines only.
    limit_source = root / "limited.lsyn"
    def limited(limit):
        limit_source.write_text(example.read_text()
            .replace("stdin.lines()", f"stdin.lines(max_bytes = {limit}, timeout_ms = 3000)")
            .replace("files.lines(path)", f"files.lines(path, max_bytes = {limit})"))
        return commands(limit_source)

    for command in limited(4):
        for payload, out, status, err in [
                ("🌳\r\n".encode(), "1 🌳\n".encode(), 0, b""),
                ("🌳x\n".encode(), b"", 1, b"Line 1 is too long\n"),
                (b"\nabc\r", b"1 \n2 abc\r\n", 0, b""),
                (b"abcd\r", b"", 1, b"Line 1 is too long\n"),
                (b"abcd\rX\n", b"", 1, b"Line 1 is too long\n"),
                (b"\xff1234", b"", 1, b"Line 1 is too long\n")]:
            path.write_bytes(payload)
            check(command, payload, out, status, err)
            check([*command, path], b"", out, status, err)
    for command in limited(0):
        check(command, b"\r\n\nx", b"1 \n2 \n", 1, b"Line 3 is too long\n")
        check(command, b"", b"")
    for command in limited(18446744073709551615):
        check(command, b"tail", b"1 tail\n")

    data = "a\r\n🌳\n12345\r\nafter".encode()
    for command in commands(fixture.with_name("line_limit.lsyn"), "--file-io-bytes", str(len(data))):
        check(command, data, data.replace(b"a\r\n", b"a\n", 1))

    # Split CRLF at a 16 KiB block boundary, then recover a rejected
    # record including the CR and the unread suffix without charging twice.
    limit_source.write_text(fixture.with_name("line_limit.lsyn").read_text()
        .replace("return 4", "return 16383").replace("chunks(3)", "chunks(65536)"))
    first = b"a"*16383
    for tail in (b"b"*16383+b"\rX\nmore", b"b"*16383+b"\r"):
        data = first + b"\r\n" + tail
        for command in commands(limit_source, "--file-io-bytes", str(len(data))):
            check(command, data, first+b"\n"+tail)

    for call, code in [('stdin.lines(max_bytes = true)', b'E_TYPE'),
                       ('stdin.lines(max_bytes = 4, max_bytes = 4)', b'E_ARGUMENT'),
                       ('files.lines("file", timeout_ms = 1)', b'E_ARGUMENT'),
                       ('stdin.chunks(4, max_bytes = 4)', b'E_ARGUMENT')]:
        broken.write_text(f'function test() -> Int:\n    for item in {call}:\n        ignore item\n    return 0\n')
        p = subprocess.run([cli, "check", broken], capture_output=True, timeout=10)
        if p.returncode == 0 or code not in p.stderr:
            raise AssertionError((call, p.stderr))
