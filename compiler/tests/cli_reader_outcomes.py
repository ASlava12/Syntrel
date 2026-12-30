"""Conditional reader ownership in return, match, propagation and cleanup."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, example = sys.argv[1:]


def run(command, data=b"", status=0, out=b"", err=b""):
    result = subprocess.run(command, input=data, capture_output=True, timeout=25)
    if (result.returncode, result.stdout, result.stderr) != (status, out, err):
        raise AssertionError((command, data, result))


def modes(program, cases):
    source.write_text(program)
    run([cli, "build", source, app])
    for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
        for case in cases:
            run(command, *case)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    source, app = root / "reader.lsyn", root / "app"
    modes('''function maybe(yes: Bool) -> Option[Reader[Text]]:
    with val lines = stdin.lines():
        if yes:
            return Some(take lines)
        return None

match maybe(false):
    case None:
        pass
    case Some(rows):
        assert false
match maybe(true):
    case Some(rows):
        match rows.next():
            case Some(Ok(line)):
                assert line == "a"
            case _:
                assert false
    case None:
        assert false
''', [(b'a\nb\n',)])

    modes('''function checked(yes: Bool) -> Result[Reader[Text], Text]:
    with val lines = stdin.lines():
        if yes:
            return Ok(take lines)
        return Err("failed")

function first(yes: Bool) -> Result[Text, Text]:
    with val rows = checked(yes)?:
        match rows.next():
            case Some(Ok(line)):
                return Ok(line)
            case None | Some(Err(_)):
                return Err("bad")

match checked(false):
    case Err(reason):
        assert reason == "failed"
    case Ok(reader):
        assert false
match first(true):
    case Ok(line):
        assert line == "a"
    case Err(_):
        assert false
''', [(b'a\nb\n',)])

    modes('''from std import reader
function header(inout calls: Int) -> Result[Reader[Text], FileError]:
    calls += 1
    with val stream = stdin.lines():
        ignore reader.read(inout stream)?
        return Ok(take stream)
function next(inout calls: Int) -> Result[Reader[Text], FileError]:
    with val a = files.lines(""):
        with val stream = header(inout calls)?:
            return Ok(take stream)
var n = 0
match next(inout n):
    case Ok(lines):
        match lines.next():
            case Some(Ok(line)):
                assert line == "b"
            case _:
                assert false
    case Err(_):
        assert false
assert n == 1
''', [(b'a\nb\n',)])

    modes('''from std import reader
function header() -> Result[Reader[Text], FileError]:
    with val stream = stdin.lines(max_bytes = 2):
        ignore reader.read(inout stream)?
        return Ok(take stream)

function forward() -> Result[Reader[Text], FileError]:
    with val unused = files.lines(""):
        with val rows = header()?:
            return Ok(take rows)

match forward():
    case Err(FileError.TooLarge):
        pass
    case Err(_):
        assert false
    case Ok(_):
        assert false
with val more = stdin.text_chunks(3):
    match more.next():
        case Some(Ok(line)):
            assert line == "abc"
        case _:
            assert false
''', [(b'abc\n',)])

    # Reader dispatch moves Some before None. Keep each inferred value
    # attached to its original arm, including the deferred read.
    modes('''function optional(yes: Bool) -> Option[Reader[Bytes]]:
    with val src = stdin.chunks(2):
        if yes:
            return Some(take src)
        return None

function empty(item: Option[Result[Bytes, FileError]]) -> Bool:
    match item:
        case Some(Ok(_)):
            return false
        case None | Some(Err(_)):
            return true

function collect(yes: Bool):
    val items = if false:
        ([1], [], [])
    else:
        match optional(yes):
            case None:
                ([], ["missing"], [])
            case Some(stream):
                ([], [], [empty(stream.next())])
    if yes:
        assert items == ([], [], [false])
    else:
        assert items == ([], ["missing"], [])
collect(false)
collect(true)
''', [(b"abc",)])

    # Discard, return from a match arm and preserve buffered stdin.
    modes('''function optional(yes: Bool) -> Option[Reader[Bytes]]:
    with val src = stdin.chunks(2):
        if yes:
            return Some(take src)
        return None

function pass_on() -> Result[Reader[Bytes], Text]:
    match optional(true):
        case Some(stream):
            ignore stream.next()
            return Ok(take stream)
        case None:
            return Err("none")

match optional(true):
    case Some(_):
        pass
    case None:
        assert false
match pass_on():
    case Err(_):
        assert false
    case Ok(stream):
        defer:
            ignore stream.next()
        match stream.next():
            case Some(Ok(chunk)):
                assert chunk == b"cd"
            case _:
                assert false
with val more = stdin.chunks(2):
    match more.next():
        case Some(Ok(chunk)):
            assert chunk == b"gh"
        case _:
            assert false
''', [(b"abcdefgh",)])

    # The body result survives stream cleanup. A deferred read advances stdin.
    modes('''val first = with val lines = stdin.lines():
    defer:
        ignore lines.next()
    lines.next()
match first:
    case Some(Ok(line)):
        assert line == "a"
    case _:
        assert false
val second = with val reader = stdin.lines():
    with val numbered = enumerate(inout reader, start = 10):
        numbered.next()
match second:
    case Some((number, Ok(line))):
        assert number == 10
        assert line == "c"
    case _:
        assert false
val last = with val lines = stdin.lines():
    val pair = with val numbers = enumerate(inout lines):
        numbers.next()
    match pair:
        case Some((_, Ok(text))):
            assert text == "d"
        case _:
            assert false
    if true:
        val lines = "shadow"
        assert lines == "shadow"
    lines.next()
match last:
    case Some(Ok(text)):
        assert text == "e"
    case _:
        assert false
''', [(b"a\nb\nc\nd\ne\n",)])

    modes('''function open_stream(ok: Bool) -> Result[Reader[Bytes], Text]:
    if not ok:
        return Err("denied")
    with val src = stdin.chunks(2):
        return Ok(take src)

function chunk(ok: Bool) -> Result[Bytes, Text]:
    return with val stream = open_stream(ok)?:
        match stream.next():
            case Some(Ok(data)):
                Ok(data)
            case None | Some(Err(_)):
                Err("empty")

match chunk(false):
    case Err(reason):
        assert reason == "denied"
    case Ok(_):
        assert false
match chunk(true):
    case Ok(data):
        assert data == b"ab"
    case Err(_):
        assert false

val tail = with val src = stdin.chunks(2):
    src.next()
match tail:
    case Some(Ok(data)):
        assert data == b"cd"
    case _:
        assert false
''', [(b"abcd",)])

    modes('''function stop() -> Result[Unit, Text]:
    return Err("stop")

function work(early: Bool) -> Result[Unit, Text]:
    val unused = with val stream = stdin.chunks(1):
        defer:
            ignore stream.next()
        if early:
            return Ok(())
        stop()?
        true
    assert false
    return Ok(())

match work(true):
    case Ok(_):
        pass
    case Err(_):
        assert false
match work(false):
    case Err(reason):
        assert reason == "stop"
    case Ok(_):
        assert false
var i = 0
while i < 3:
    val ignored = with val stream = stdin.chunks(1):
        defer:
            ignore stream.next()
        i += 1
        if i == 1:
            continue
        if i == 2:
            break
        0
    assert false
val remaining = with val stream = stdin.chunks(1):
    stream.next()
match remaining:
    case Some(Ok(value)):
        assert value == b"e"
    case _:
        assert false
''', [(b"abcde",)])

    fixture = root / "data.txt"
    fixture.write_bytes("cat\n猫\n".encode())
    modes(f'''function open_file(path: Text) -> Reader[Text]:
    with val src = files.lines(path):
        ignore src.next()
        return take src

val pair = with val top = files.lines("{fixture}", max_bytes = 3):
    val bottom = with val src = open_file("{fixture}"):
        src.next()
    (top.next(), bottom)

match pair:
    case (Some(Ok(a)), Some(Ok(b))):
        assert a == "cat"
        assert b == "猫"
    case _:
        assert false
''', [(b"",)])

    factory = '''function open_rows() -> Option[Reader[Text]]:
    with val rows = stdin.lines():
        return Some(take rows)
'''
    for code, program in [
        ("E_ACCESS", "val leak = with val rows = stdin.lines():\n    rows"),
        ("E_ACCESS", "val leak = with val rows = stdin.lines():\n    with val items = enumerate(inout rows):\n        items"),
        ("E_NAME", "val result = with val rows = stdin.lines():\n    val rows = 1\n    rows"),
        ("E_NAME", "val result = with val rows = stdin.lines():\n    true\nignore rows.next()"),
        ("E_MUST_USE", "val lost = with val rows = stdin.lines():\n    rows.next()"),
        ("E_MATCH", "val missing = with val rows = stdin.lines():\n    pass"),
        ("E_ACCESS", factory + "val leak = open_rows()"),
        ("E_ACCESS", factory + "ignore open_rows()"),
        ("E_ACCESS", factory + "val f = open_rows"),
        ("E_ACCESS", factory + "match open_rows():\n    case Some(rows):\n        val leak = rows\n    case None:\n        pass"),
        ("E_ACCESS", factory + "match open_rows():\n    case value:\n        ignore value"),
        ("E_MATCH", factory + "match open_rows():\n    case Some(rows):\n        pass"),
        ("E_ACCESS", factory.replace("take rows", "rows")),
        ("E_ACCESS", "function bad(inout x: Reader[Text]) -> Option[Reader[Text]]:\n    return Some(take x)"),
        ("E_TYPE", factory.replace("Reader[Text]", "Reader[Bytes]")),
    ]:
        source.write_text(program + "\n")
        p = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        if p.returncode != 1 or f"error[{code}]".encode() not in p.stderr:
            raise AssertionError((program, p))

    source.write_text(factory)
    for mode in ("run", "jit", "emit-ir"):
        p = subprocess.run([cli, mode, source, "open_rows"], capture_output=True, timeout=10)
        assert p.returncode == 1 and b"error[E_ABI]" in p.stderr, p

    data = root / "feed"
    run([cli, "build", example, app])
    split = root / "split"
    subprocess.run([cli, "build", "--session", example, split], input=b":quit\n",
                   capture_output=True, check=True, timeout=30)
    for command in ([cli, "start", example], [cli, "start-jit", example], [app], [split]):
        args = [*command, data]
        data.unlink(missing_ok=True)
        run(args, status=1, err=b"Cannot open feed\n")
        data.write_bytes(b"")
        run(args, status=1, err=b"Empty feed\n")
        data.write_bytes(b"not ready\n")
        run(args, status=1, err=b"Expected # ready\n")
        data.write_bytes(b"# ready\nabc\ndef\n")
        run(args, out=b"abc\ndef\n")
        data.write_bytes(b"# ready\nabc\n\xff")
        run(args, status=1, out=b"abc\n", err=b"Cannot read line 3\n")

    # Keep one caller-owned file open throughout repeated successful and
    # failed transfers. A missing close will exhaust this small budget.
    data.write_bytes(b"first\nsecond\n")
    source.write_text(f'''function maybe[T](path: Text, sample: T, ready: Bool) -> Option[Reader[T]]:
    with val src = files.lines(path):
        if ready:
            return Some(take src)
        return None

function checked(path: Text) -> Result[Reader[Text], Text]:
    with val src = files.lines(path):
        return Err("unavailable")

with val outer = files.lines("{data}"):
    for n in range(0, 128):
        match checked("{data}"):
            case Err(reason):
                assert reason == "unavailable"
            case Ok(_):
                assert false
        match maybe("{data}", "", false):
            case None:
                pass
            case Some(_):
                assert false
        val read = match maybe("{data}", "", true):
            case Some(rows):
                match rows.next():
                    case Some(Ok(line)):
                        line
                    case None | Some(Err(_)):
                        ""
            case None:
                ""
        assert read == "first"
    match outer.next():
        case Some(Ok(line)):
            assert line == "first"
        case _:
            assert false
''')

    def limit_descriptors():
        import resource
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        if soft == resource.RLIM_INFINITY or soft > 48:
            resource.setrlimit(resource.RLIMIT_NOFILE, (48, hard))

    run([cli, "build", source, app])
    for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
        p = subprocess.run(command, capture_output=True, timeout=25, preexec_fn=limit_descriptors)
        if p.returncode or p.stdout or p.stderr:
            raise AssertionError((command, p))
