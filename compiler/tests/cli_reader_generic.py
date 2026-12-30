"""Reader type inference, bounded library operations and match arm context."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, example = sys.argv[1:]


def run(command, data=b"", status=0, output=b"", error=b""):
    result = subprocess.run(command, input=data, capture_output=True, timeout=30)
    if (result.returncode, result.stdout, result.stderr) != (status, output, error):
        raise AssertionError((command, data, result))


def modes(source):
    run([cli, "build", source, app])
    return ([cli, "start", source], [cli, "start-jit", source], [app])


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    app, source, data = root / "app", root / "probe.lsyn", root / "data"
    data.write_bytes("a\r\n\n東京\nlast".encode())
    for command in modes(example):
        run([*command, "1", "2", data], output="\n東京\n".encode())
        run([*command, "3", "100", data], output=b"last\n")
        run([*command, "10", "1", data])
        run([*command, "1", "0"], b"\xff")
        run([*command, "0", "1"], b"a\n\xff\n", output=b"a\n")
        run([*command, "0", "2"], b"a\n\xff\n", 1, error=b"Invalid UTF-8 at byte 2\n")
        run([*command, "1", "1"], b"\xff\na\n", 1, error=b"Invalid UTF-8 at byte 0\n")
        for args in ([], ["-1", "1"], ["1", "18446744073709551616"]):
            run([*command, *args], status=64, error=b"Usage: line_window SKIP COUNT [FILE]\n")

    data.write_bytes(b"abc")
    source.write_text(f'''from std import reader

function first[T](inout rows: Reader[T]) -> Result[Option[T], FileError]:
    return reader.read(inout rows)

function inspect() -> Result[Bool, FileError]:
    with val lines = stdin.lines():
        assert reader.skip(inout lines, 0)? == 0
        assert reader.read_up_to(inout lines, 0)? == []
        assert reader.skip(inout lines, 1)? == 1
        val batch = reader.read_up_to(inout lines, 2)?
        assert batch == ["a", "b"]
        assert first(inout lines)? == Some("c")
        assert first(inout lines)? == None
    with val bytes = files.chunks("{data}", 1):
        assert first(inout bytes)? == Some(b"a")
        assert reader.read_up_to::[Bytes](inout bytes, 2)? == [b"b", b"c"]
        assert reader.skip(inout bytes, 3)? == 0
    with val text = files.text_chunks("{data}", 1):
        assert first(inout text)? == Some("a")
        assert reader.skip(inout text, 18446744073709551615)? == 2
    return Ok(true)

@entry
function main() -> ExitStatus:
    match inspect():
        case Ok(true):
            return ExitStatus(0)
        case Ok(false) | Err(_):
            return ExitStatus(1)
''')
    for command in modes(source):
        run(command, b"header\na\nb\nc\n")

    source.write_text('''from std import reader

function consume() -> Result[Int, FileError]:
    var total = 0
    with val lines = stdin.lines():
        while case Some(line) = reader.read(inout lines)?:
            if line == "stop":
                break
            if line.is_empty():
                continue
            total += 1
    return Ok(total)

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    match consume():
        case Ok(total):
            stdout.write_line(f"{total}")?
            return Ok(ExitStatus(0))
        case Err(_):
            return Ok(ExitStatus(1))
''')
    for command in modes(source):
        run(command, b"", output=b"0\n")
        run(command, b"a\n\nb", output=b"2\n")
        run(command, b"a\nstop\n\xff\n", output=b"1\n")
        run(command, b"a\n\xff\n", status=1)

    # Both pending arms must see their own captures and local declarations.
    source.write_text('''
function choose(args: List[Text]) -> (Text, Option[Text], List[Text]):
    val value = "outside"
    val result = match args:
        case [value]:
            val copy = value
            (copy, None, [])
        case [value, other]:
            (value, Some(other), [])
        case [value, other, last]:
            (value, Some(other), [last])
        case _:
            return ("missing", None, [])
    assert value == "outside"
    return result

@entry
function main() -> ExitStatus:
    assert choose(["a"]) == ("a", None, [])
    assert choose(["a", "b"]) == ("a", Some("b"), [])
    assert choose(["a", "b", "c"]) == ("a", Some("b"), ["c"])
    val x = if true:
        None
    else:
        Some(4)
    assert x == None
    return ExitStatus(0)
''')
    for command in modes(source):
        run(command)

    # A speculative specialization before None must roll back without
    # duplicating either the generated function or the inout mutation.
    source.write_text("""function bump(inout calls: UInt[64]) -> UInt[64]:
    calls += 1
    return calls

function identity[T](value: T) -> T:
    return value

function choose(flag: Bool, inout calls: UInt[64]) -> UInt[64]:
    val pair = if flag:
        (identity(bump(inout calls)), None)
    else:
        (bump(inout calls), Some("other"))
    return pair[0]

@entry
function main() -> ExitStatus:
    var calls: UInt[64] = 0
    assert choose(true, inout calls) == 1
    assert choose(false, inout calls) == 2
    assert calls == 2
    return ExitStatus(0)
""")
    for command in modes(source):
        run(command)
    split = root / "split"
    report = subprocess.run([cli, "build", "--session", source, split],
                            input=b":quit\n", capture_output=True, check=True, timeout=30)
    assert b"OK: 4 functions" in report.stdout, report
    run([split])

    for code, program in [
        ("E_TYPE", "val x = if true:\n    None\nelse:\n    42"),
        ("E_INFER", "val x = if true:\n    None\nelse:\n    None"),
        ("E_NAME", "val x = if true:\n    unknown\nelse:\n    Some(1)"),
        ("E_TYPE", "function f[T](inout r: Reader[List[T]]):\n    pass"),
        ("E_ACCESS", "function f[T](inout r: Reader[T]):\n    val alias = r\nwith val input = stdin.lines():\n    f(inout input)"),
        ("E_ACCESS", "with val r = stdin.lines():\n    ignore reader.read(r)"),
        ("E_INTERFACE", "with val r = stdin.lines():\n    ignore reader.read::[Bytes](inout r)"),
        ("E_INTERFACE", "with val r = stdin.lines():\n    ignore reader.read::[Int](inout r)"),
    ]:
        source.write_text("from std import reader\n" + program + "\n")
        result = subprocess.run([cli, "check", source], capture_output=True, timeout=15)
        if result.returncode != 1 or f"error[{code}]".encode() not in result.stderr:
            raise AssertionError((program, result))
        if "reader.read::[" in program:
            expected = b"Bytes" if "[Bytes]" in program else b"Int"
            assert b"Reader[Text].next() returns Option[Result[Text, FileError]]" in result.stderr, result
            assert b"requires Option[Result[" + expected + b", E]]" in result.stderr, result

    # Skip a binary prefix, read a record across a 64 KiB boundary and
    # retain EOF. An initial failure must not advance the offset.
    source.write_text(r'''from std import reader

@entry
function main(args: List[Text]) -> Result[Unit]:
    var src = reader.chunks_from(args[0], 4)
    var rows = reader.records(b"\n", require_separator = true)?
    val first = rows.read(inout src)?
    match first:
        case Some(bytes):
            assert bytes.byte_length() == 65537
            assert bytes.starts_with(b"a") and bytes.ends_with(b"z")
        case None:
            assert false
    assert rows.read(inout src)? == Some(b"ok")
    assert rows.read(inout src)? == None
    assert reader.read(inout src)? == None
    var past = reader.chunks_from(args[0], 1000000)
    assert reader.read(inout past)? == None
    var retry = reader.chunks_from(args[1], 2)
    match retry.next():
        case Some(Err(FileError.NotFound)):
            pass
        case _:
            assert false
    files.write_bytes(args[1], b"xxhello")?
    assert reader.read(inout retry)? == Some(b"hello")
    assert reader.read(inout retry)? == None
    files.write_bytes(args[1], b"xxhelloagain")?
    assert reader.read(inout retry)? == None
    return Ok(())
''')
    data.write_bytes(b"\x00\xff\n\t" + b"a" * 65536 + b"z\nok\n")
    for i, command in enumerate(modes(source)):
        run([*command, data, root / f"retry{i}"])
