"""Lexical reader ownership, pull, exhaustion and cleanup across execution modes."""
from pathlib import Path
import random
import subprocess
import resource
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
    modes((Path(__file__).parent / "fixtures" / "reader_frames.lsyn").read_text(), [(b"",)])
    modes((Path(__file__).parent / "fixtures" / "reader_records.lsyn").read_text(), [(b"",)])
    for name in ("header_records", "reader_finish", "decoded_records"):
        modes((Path(__file__).parent / "fixtures" / (name + ".lsyn")).read_text(), [(b"",)])
    # A deferred step borrows the reader only for that call. Breaking the
    # first loop leaves the second byte available and the reader open.
    modes(r'''@entry
function main() -> Result[Unit]:
    with val src = stdin.chunks(size = 1):
        for result from src.next():
            stdout.write_bytes(result?)?
            break
        for result from src.next():
            stdout.write_bytes(result?)?
    return Ok(())
''', [(b"",), (b"abcd", 0, b"abcd")])
    # Exercise lexical stdin ownership and EOF propagation through the entry point.
    demo = Path(__file__).resolve().parents[2] / "examples/protocol/read_frames.lsyn"
    run([cli, "build", "-O2", demo, app])
    sample = b"\x01\x00\x03a\x00b\x02\x00\x01!\x01\x00\x00"
    for command in ([cli, "start", demo], [cli, "start-jit", demo], [app]):
        run(command)
        run(command, sample * 64, out=b"a\x00b" * 64)
        for tail, reason in [(b"\x01", b"Incomplete"), (b"\x01\x00\x02x", b"Incomplete"),
                             (b"\x01\x10\x01", b"Decode")]:
            result = subprocess.run(command, input=sample + tail, capture_output=True, timeout=25)
            assert result.returncode == 1 and result.stdout == b"a\x00b", result
            assert b"FrameReadError" in result.stderr and reason in result.stderr, result
    payloads = demo.with_name("read_payloads.lsyn")
    run([cli, "build", "-O2", payloads, app])
    sample = b"XY\x00XY\x7f" + b"x" * 127 + b"XY\x80\x01" + bytes(range(128))
    expected = b"x" * 127 + bytes(range(128))
    for command in ([cli, "start", payloads], [cli, "start-jit", payloads], [app]):
        run(command, sample, out=expected)
        for tail, reason in [(b"X", b".Incomplete"), (b"XY\x80", b".Incomplete"),
                             (b"XY\x02x", b".Incomplete"), (b"XZ", b".Decode"),
                             (b"XY\x80\x00", b".Decode"), (b"XY\x81\x80\x04", b".Decode")]:
            result = subprocess.run(command, input=sample + tail, capture_output=True, timeout=25)
            assert result.returncode == 1 and result.stdout == expected, result
            assert b"DecodeError[" in result.stderr and reason in result.stderr, result
    # Independent byte-order oracle, including nonstandard widths and leading zeros.
    expected = bytearray()
    for width in range(1, 9):
        for order in ("big", "little"):
            for value in (0, 1, (1 << (8 * width)) - 1, 0x0102030405060708 >> (8 * (8 - width))):
                expected.extend(value.to_bytes(width, order))
            expected.extend((3).to_bytes(width, order) + b"\x00\xffz")
    modes(r'''from std import reader
@entry
function main() -> Result[Unit]:
    val pattern: UInt[64] = 0x0102030405060708
    for width in range(1 as UInt[64], 9 as UInt[64]):
        val shift = (8 - width) * 8
        for little in [false, true]:
            val frames = reader.LengthPrefixed(width, little_endian = little)
            stdout.write_bytes(frames.encode_length(0)?)?
            stdout.write_bytes(frames.encode_length(1)?)?
            stdout.write_bytes(frames.encode_length((~(0 as UInt[64])) >> shift)?)?
            stdout.write_bytes(frames.encode_length(pattern >> shift)?)?
            stdout.write_bytes(frames.encode(b"\x00\xffz")?)?
    return Ok(())
''', [(b"", 0, bytes(expected))])
    # The prefix fits without constructing an eight-byte temporary. A separate
    # header can also be emitted when the combined record exceeds the blob cap.
    source.write_text(r'''from std import reader
@entry
function main() -> Result[Unit]:
    val frames = reader.LengthPrefixed(1)
    stdout.write_bytes(frames.encode(b"ab")?)?
    val data = b"abc"
    stdout.write_bytes(frames.encode_length(data.byte_length())?)?
    stdout.write_bytes(data)?
    return Ok(())
''')
    flags = ["--blob-bytes", "3"]
    run([cli, "build", "-O2", *flags, source, app])
    for command in ([cli, "start", *flags, source], [cli, "start-jit", *flags, source], [app]):
        run(command, out=b"\x02ab\x03abc")
    # Match the whole-file oracle for many records per chunk, a cross-chunk
    # separator, empty records, and binary data that would fail UTF-8 decoding.
    binary = root / "binary"
    sep = b"\xff\0\xff"
    data = sep.join([b"", bytes(range(256)), b"", b"\x80", b"\xff\0", b"tail"] * 8)
    binary.write_bytes(data)
    expected = b"".join(field + b"\n" for field in data.split(sep))
    modes(r'''from std import reader
@entry
function main() -> Result[Unit]:
    for width in [1 as UInt[64], 2, 3, 5, 23, 257, 4096]:
        var records = reader.records(b"\xff\x00\xff")?
        with val chunks = files.chunks("PATH", width):
            while case Some(item) = records.read(inout chunks)?:
                stdout.write_bytes(item + b"\n")?
    return Ok(())
'''.replace("PATH", str(binary)), [(b"", 0, expected * 7)])
    # Every chunk ends in a possible CRLF. Only the last CR is followed by LF.
    data = (b"a" * 1023 + b"\r") * 1024 + b"\nrest\r\n"
    binary.write_bytes(data)
    modes(r'''from std import reader
@entry
function main() -> Result[Unit]:
    var records = reader.records(b"\r\n", require_separator = true)?
    with val src = files.chunks("PATH", 1024):
        while case Some(item) = records.read(inout src)?:
            stdout.write_bytes(item + b"\n")?
    return Ok(())
'''.replace("PATH", str(binary)), [(b"", 0, data.replace(b"\r\n", b"\n"))])
    # Typed frame reader. The wire size includes the header itself.
    messages = [b"", b"xyz", bytes(range(256)), b"\x00"] * 2
    binary.write_bytes(b"".join((len(body) + 3).to_bytes(2, "big") + bytes([i]) + body
                                for i, body in enumerate(messages)))
    modes(r'''@derive(BinaryHeader)
struct Envelope:
    @frame_length
    total: UInt[16]
    kind: UInt[8]

@entry
function main() -> Result[Unit]:
    for width in [1 as UInt[64], 2, 5, 23, 4096]:
        var frames = decoder_Envelope(max_bytes = 256).records()
        var i: UInt[8] = 0
        with val chunks = files.chunks("PATH", width):
            while case Some((header, body)) = frames.read(inout chunks)?:
                assert header.kind == i
                assert (header.total as UInt[64]) == body.byte_length() + 3
                stdout.write_bytes(body)?
                i += 1
        assert i == 8
    return Ok(())
'''.replace("PATH", str(binary)), [(b"", 0, b"".join(messages) * 5)])
    # Feed fragments to the decoder directly and compare every frame with
    # lengths produced independently of the Syntrel reader.
    records = [b"", b"\x00\xff", bytes(range(256)), b"z", b""] * 4
    binary.write_bytes(b"".join(len(r).to_bytes(3, "little") + r for r in records))
    modes(r'''from std import reader
@entry
function main() -> Result[Unit]:
    val format = reader.LengthPrefixed(width = 3, max_bytes = 256, little_endian = true)
    for width in [1 as UInt[64], 2, 13, 4096]:
        var decoder = format.buffer()
        for result in files.chunks("PATH", width):
            val data = result?
            var start: UInt[64] = 0
            while case Some((item, next)) = decoder.push_at(data, start)?:
                stdout.write_bytes(item + b"\n")?
                start = next
        assert decoder.is_empty()
    return Ok(())
'''.replace("PATH", str(binary)), [(b"", 0, b"".join(r + b"\n" for r in records) * 4)])
    # One MiB on disk, but only 16 KiB of live logical Text/Bytes payload.
    # The 1023-byte reads drift across all 1024 possible record boundaries.
    binary.write_bytes((b"\xff" + b"a" * 1020 + b"\0\r\n") * 1024)
    limited = Path(__file__).parent / "fixtures" / "reader_records_limit.lsyn"
    flags = ["--blob-bytes", "1024", "--blob-live-bytes", "16384"]
    run([cli, "build", "-O2", *flags, limited, app])
    for command in ([cli, "start", *flags, limited], [cli, "start-jit", *flags, limited], [app]):
        run([*command, binary], out=b"1024\n")
    # A single oversized line must be drained without building a 1 MiB blob.
    filtering = Path(__file__).resolve().parents[2] / "examples/protocol/filter_readings.lsyn"
    huge = b"x" * (1024 * 1024)
    batch = b'{"value":7}\n' + huge + b'\r\n!\n{"value":-2}\n' + huge
    run([cli, "build", "-O2", *flags, filtering, app])
    for command in ([cli, "start", *flags, filtering], [cli, "start-jit", *flags, filtering], [app]):
        run(command, data=batch, out=b"7\n-2\n", err=b"oversized 2\ninvalid 3\noversized 5\n")
    # Compare streaming discard against a complete split, including overlapping
    # separators shorter and longer than the seven-byte input chunks.
    skip = Path(__file__).parent / "fixtures" / "reader_skip.lsyn"
    run([cli, "build", "-O2", skip, app])
    rng = random.Random(914)
    for sep in ("a", "aa", "aba", "abab", "aaabaaa", "ababaaba", "a" * 10 + "b"):
        data = sep.join("".join(rng.choices("abc", k=rng.randrange(32))) for _ in range(4000))
        items = data.split(sep)
        expected = [x if len(x) + len(sep) <= 12 else "!" for x in items[:-1]]
        if items[-1]:
            expected.append(items[-1] if len(items[-1]) <= 12 else "!")
        run([app, sep], data=data.encode(), out="".join(x + "\n" for x in expected).encode())
    # Same drift, now with the length split across two chunks at the boundary.
    binary.write_bytes((b"\x03\xfe\xff" + b"a" * 1020 + b"\0") * 1024)
    source.write_text("""from std import reader
@entry
function main(args: List[Text]) -> Result[Unit]:
    var frames = reader.LengthPrefixed(width = 2, max_bytes = 1022)
    var count = 0
    with val src = files.chunks(args[0], 1023):
        while case Some(item) = frames.read(inout src)?:
            assert item.byte_length() == 1022
            assert item[0] == 255 and item[1021] == 0
            count += 1
    assert count == 1024
    return Ok(())
""")
    run([cli, "build", "-O2", *flags, source, app])
    for command in ([cli, "start", *flags, source], [cli, "start-jit", *flags, source], [app]):
        run([*command, binary])
    # Repeat the same drift and live-byte budget with the generic ULEB128 cursor.
    binary.write_bytes((b"\xfe\x07\xff" + b"a" * 1020 + b"\0") * 1024)
    source.write_text(source.read_text().replace("reader.LengthPrefixed(width = 2, max_bytes = 1022)",
                                                 "reader.UlebLengthBuffer(max_bytes = 1022).records()"))
    run([cli, "build", "-O2", *flags, source, app])
    for command in ([cli, "start", *flags, source], [cli, "start-jit", *flags, source], [app]):
        run([*command, binary])
    modes(Path(example).read_text(), [
        (b"name\r\n\nAda\n", 0, b"Columns: name\n1 \n2 Ada\n"),
        (b"", 2, b"", b"Missing header\n"),
        (b"\xff", 1, b"", b"Cannot read header\n"),
        (b"field\n\xff", 1, b"Columns: field\n", b"Cannot read record 1\n"),
    ])

    # Unwind an inner file first. The outer defer still owns stdin and its limit.
    # After close, the buffered suffix is available to the next reader.
    modes('''function stop() -> Result[Unit, Bool]:
    return Err(false)

function consume() -> Result[Unit, Bool]:
    with val first = stdin.lines(max_bytes = 3):
        defer:
            ignore first.next()
        ignore first.next()
        with val missing = files.lines(""):
            ignore missing.next()
            stop()?
    return Ok(())

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    ignore consume()
    with val other = stdin.lines():
        for row in other:
            match row:
                case Ok(line):
                    stdout.write_line(line)?
                case Err(_):
                    return Ok(ExitStatus(1))
            break
        match other.next():
            case Some(Ok(line)):
                stdout.write_line(line)?
            case None | Some(Err(_)):
                return Ok(ExitStatus(2))
        match other.next():
            case None:
                return Ok(ExitStatus(0))
            case Some(Ok(_) | Err(_)):
                return Ok(ExitStatus(3))
''', [(b"a\nb\nc\nd\n", 0, b"c\nd\n"), (b"a\nlong\nd\n", 0, b"long\nd\n")])

    # Both continue and break leave the with block and release stdin.
    modes('''@entry
function main() -> ExitStatus:
    for i in range(0, 3):
        with val reader = stdin.lines():
            ignore reader.next()
            if i == 0:
                continue
            break
    with val more = stdin.lines():
        match more.next():
            case Some(Ok(line)):
                assert line == "third"
            case None | Some(Err(_)):
                return ExitStatus(1)
    return ExitStatus(0)
''', [(b"first\nsecond\nthird\n",)])

    data = root / "data"
    data.write_bytes(b"abc")
    for kind, expected in (("chunks", 'b"a"'), ("text_chunks", '"a"'), ("lines", '"abc"')):
        size = "" if kind == "lines" else ", 1"
        for stream in (f'files.{kind}("{data}"{size})', f'stdin.{kind}({size[2:]})'):
            modes(f'''@entry
function main() -> ExitStatus:
    with val reader = {stream}:
        match reader.next():
            case Some(Ok(value)):
                assert value == {expected}
            case None | Some(Err(_)):
                return ExitStatus(1)
        for part in reader:
            ignore part
        match reader.next():
            case None:
                return ExitStatus(0)
            case Some(Ok(_) | Err(_)):
                return ExitStatus(2)
''', [(b"abc",)])

    modes('''@entry
function main() -> ExitStatus:
    with val rows = stdin.lines(max_bytes = 2):
        match rows.next():
            case Some(Err(FileError.TooLarge)):
                pass
            case None | Some(Ok(_) | Err(_)):
                return ExitStatus(1)
        match rows.next():
            case None:
                return ExitStatus(0)
            case Some(Ok(_) | Err(_)):
                return ExitStatus(2)
''', [(b"abc\nnext\n",)])

    for code, body in [
        ("E_ACCESS", "val alias = rows"),
        ("E_ACCESS", "val f: () -> Option[Result[Text, FileError]] effects [io] = () => rows.next()"),
        ("E_MUST_USE", "rows.next()"),
        ("E_ARGUMENT", "ignore rows.next(3)"),
        ("E_NAME", "pass\nignore rows.next()"),
        ("E_EFFECT", "ignore rows.next()"),
    ]:
        program = "with val rows = stdin.lines():\n    " + body + "\n"
        if code == "E_EFFECT":
            program = "function read():\n    effects []\n    " + program.replace("\n", "\n    ")
        source.write_text(program)
        result = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        if result.returncode != 1 or f"error[{code}]".encode() not in result.stderr:
            raise AssertionError((program, result))

    # Pull from two named outer readers while an anonymous loop owns the top
    # position. Breaking out must leave both named streams at their new offsets.
    modes(f'''@entry
function main() -> ExitStatus:
    with val lines = stdin.lines(max_bytes = 3):
        with val bytes = files.chunks("{data}", 1):
            for part in files.text_chunks("{data}", 2):
                ignore part
                match lines.next():
                    case Some(Ok(line)):
                        assert line == "one"
                    case None | Some(Err(_)):
                        return ExitStatus(1)
                match bytes.next():
                    case Some(Ok(value)):
                        assert value == b"a"
                    case None | Some(Err(_)):
                        return ExitStatus(2)
                break
            match lines.next():
                case Some(Err(FileError.TooLarge)):
                    pass
                case None | Some(Ok(_) | Err(_)):
                    return ExitStatus(3)
            match bytes.next():
                case Some(Ok(value)):
                    assert value == b"b"
                case None | Some(Err(_)):
                    return ExitStatus(4)
    return ExitStatus(0)
''', [(b"one\nlong\n",)])

    # A deferred pull belongs to the reader stack at registration, even
    # when return unwinds a third reader before executing the action.
    modes(f'''function sample() -> Int:
    with val rows = stdin.lines():
        with val extra = files.lines("{data}"):
            defer:
                ignore rows.next()
            with val last = files.lines("{data}"):
                return 1
@entry
function main() -> ExitStatus:
    assert sample() == 1
    with val rest = stdin.lines():
        match rest.next():
            case Some(Ok(value)):
                assert value == "remaining"
            case None | Some(Err(_)):
                return ExitStatus(1)
    return ExitStatus(0)
''', [(b"skip\nremaining\n",)])

    compare = Path(example).with_name("compare_lines.lsyn")
    run([cli, "build", compare, app])
    left, right = root / "left", root / "right"
    for command in ([cli, "start", compare], [cli, "start-jit", compare], [app]):
        for a, b, status, out, err in [
            (b"", b"", 0, b"", b""),
            (b"x\r\n\r\ny", b"x\n\ny\n", 0, b"", b""),
            (b"x\na", b"x\nb", 1, b"First difference at line 2\n", b""),
            (b"x", b"", 1, f"{right} ends before line 1\n".encode(), b""),
            (b"", b"x", 1, f"{right} has extra lines\n".encode(), b""),
            (b"x\n\xff", b"x", 2, b"", f"Cannot read {left} at line 2\n".encode()),
            (b"x", b"\xff", 2, b"", f"Cannot read {right} at line 1\n".encode()),
        ]:
            left.write_bytes(a)
            right.write_bytes(b)
            run([*command, left, right], b"", status, out, err)

    # Only the relative depth changes in the pull instruction. Reusing an
    # object's old code here silently reads the wrong file.
    left.write_bytes(b"left")
    right.write_bytes(b"right")

    def select(reader):
        source.write_text(f'''@entry
function main() -> Result[ExitStatus, ConsoleError]:
    with val first = files.lines("{left}"):
        with val other = files.lines("{right}"):
            match {reader}.next():
                case Some(Ok(line)):
                    stdout.write_line(line)?
                case None | Some(Err(_)):
                    return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
''')

    select("first")
    with subprocess.Popen([cli, "build", "--session", source, app], text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        try:
            for index, (reader, expected) in enumerate([("first", b"left\n"), ("other", b"right\n"),
                                                         ("first", b"left\n")]):
                if index:
                    select(reader)
                    proc.stdin.write("\n")
                    proc.stdin.flush()
                for line in proc.stdout:
                    if line.startswith("error["):
                        raise AssertionError(line)
                    if line.startswith("AOT object "):
                        break
                else:
                    raise AssertionError("no object report")
                run([app], out=expected)
        finally:
            if proc.poll() is None:
                proc.stdin.write(":quit\n")
                proc.stdin.flush()
                proc.wait(timeout=10)

    # Pass both readers through a second function. The callee opens its own
    # stream, reads from both callers, and exits before either is exhausted.
    modes(f'''function step(inout rows: Reader[Text], inout chunks: Reader[Bytes]) -> Bool:
    with val separate = files.lines("{left}"):
        for (number, item) in enumerate(rows, start = 1):
            match item:
                case Ok(line):
                    assert number == 1 and line == "one"
                case Err(_):
                    return false
            break
        match chunks.next():
            case Some(Ok(value)):
                return value == b"a"
            case None | Some(Err(_)):
                return false

function relay(inout first: Reader[Bytes], inout second: Reader[Text]) -> Bool:
    return step(inout second, inout first)

@entry
function main() -> ExitStatus:
    with val lines = stdin.lines(max_bytes = 3):
        with val bytes = files.chunks("{data}", 1):
            assert relay(inout bytes, inout lines)
            match bytes.next():
                case Some(Ok(part)):
                    assert part == b"b"
                case None | Some(Err(_)):
                    return ExitStatus(1)
            match lines.next():
                case Some(Err(FileError.TooLarge)):
                    return ExitStatus(0)
                case None | Some(Ok(_) | Err(_)):
                    return ExitStatus(2)
''', [(b"one\nlong\n",)])

    # A propagated error leaves the stream exhausted in the caller. A new
    # reader can recover the buffered bytes after the owning scope closes.
    modes('''function get(inout stream: Reader[Text]) -> Result[Text, FileError]:
    match stream.next():
        case Some(item):
            return Ok(item?)
        case None:
            return Ok("")

@entry
function main() -> ExitStatus:
    with val lines = stdin.lines(max_bytes = 2):
        match get(inout lines):
            case Err(FileError.TooLarge):
                pass
            case Ok(_) | Err(_):
                return ExitStatus(1)
        match lines.next():
            case None:
                pass
            case Some(Ok(_) | Err(_)):
                return ExitStatus(2)
    with val fresh = stdin.text_chunks(3):
        match get(inout fresh):
            case Ok(value):
                assert value == "abc"
            case Err(_):
                return ExitStatus(3)
    return ExitStatus(0)
''', [(b"abc\n",)])

    prefix = '''function both(inout a: Reader[Text], inout b: Reader[Text]):
    ignore a.next()
    ignore b.next()

function read(inout a: Reader[Text], extra: Option[Result[Text, FileError]]):
    ignore a.next()
    ignore extra

with val rows = stdin.lines():
    with val parts = files.chunks("", 1):
        '''
    for code, program in [
        ("E_ACCESS", prefix + "both(inout rows, inout rows)"),
        ("E_ACCESS", prefix + "read(inout rows, rows.next())"),
        ("E_ACCESS", prefix + "both(rows, inout rows)"),
        ("E_TYPE", prefix + "both(inout rows, inout parts)"),
        ("E_ACCESS", "function helper(rows: Reader[Text]):\n    ignore rows.next()"),
        ("E_ACCESS", "function helper(inout rows: Reader[Text]):\n    val alias = rows"),
        ("E_ACCESS", "function helper(inout rows: Reader[Text]):\n    ignore rows as UInt[64]"),
        ("E_ACCESS", "function helper(inout rows: Reader[Text]):\n    val f: () -> Option[Result[Text, FileError]] effects [io] = () => rows.next()"),
        ("E_TYPE", "function helper(inout rows: Reader[Int]):\n    pass"),
        ("E_EFFECT", "function helper(inout rows: Reader[Text]):\n    effects [mutate]\n    ignore rows.next()"),
    ]:
        source.write_text(program + "\n")
        result = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        if result.returncode != 1 or f"error[{code}]".encode() not in result.stderr:
            raise AssertionError((program, result))

    # The public signature carries the inout mode across a module boundary.
    # Split AOT must use the same context as the code that opened the reader.
    (root / "source.lsyn").write_text('''module source

public function next_value(inout reader: Reader[Text]) -> Option[Result[Text, FileError]]:
    return reader.next()
''')
    modes('''module app
from source import next_value

@entry
function main() -> ExitStatus:
    with val stream = stdin.lines():
        match next_value(inout stream):
            case Some(Ok(line)):
                assert line == "hello"
            case None | Some(Err(_)):
                return ExitStatus(1)
    return ExitStatus(0)
''', [(b"hello\n",)])
    split = root / "split"
    subprocess.run([cli, "build", "--session", source, split], input=b":quit\n",
                   capture_output=True, check=True, timeout=25)
    run([split], b"hello\n")

    modes('''function after_header() -> Reader[Text]:
    with val lines = stdin.lines(max_bytes = 12):
        ignore lines.next()
        return take lines

with val rows = after_header():
    match rows.next():
        case Some(Ok(line)):
            assert line == "a"
        case _:
            assert false
    for item in rows:
        match item:
            case Ok(line):
                assert line == "b"
            case Err(_):
                assert false
        break
with val more = stdin.lines():
    match more.next():
        case Some(Ok(line)):
            assert line == "c"
        case _:
            assert false
''', [(b'header\na\nb\nc\n',)])

    modes('''function chunks(inout count: Int) -> Reader[Bytes]:
    with val stream = stdin.chunks(2):
        count += 1
        defer:
            ignore stream.next()
        with val unused = files.lines(""):
            return take stream

function rest() -> Reader[Bytes]:
    var n = 0
    with val parts = chunks(inout n):
        assert n == 1
        match parts.next():
            case Some(Ok(bytes)):
                assert bytes == b"cd"
            case _:
                assert false
        return take parts

with val more = rest():
    match more.next():
        case Some(Ok(bytes)):
            assert bytes == b"ef"
        case _:
            assert false
''', [(b'abcdef',)])

    # The returned token preserves line mode, byte limit and the unread suffix.
    modes('''function limited() -> Reader[Text]:
    with val stream = stdin.lines(max_bytes = 2):
        return take stream
with val stream = limited():
    match stream.next():
        case Some(Err(FileError.TooLarge)):
            pass
        case _:
            assert false
with val other = stdin.text_chunks(3):
    match other.next():
        case Some(Ok(line)):
            assert line == "abc"
        case _:
            assert false
''', [(b"abc\n",)])

    # A caller adopts a stream returned by another module, including in
    # per-function native builds where the entry and factory are separate.
    (root / "source.lsyn").write_text('''module source
public function open_rows() -> Reader[Text]:
    with val rows = stdin.lines():
        ignore rows.next()
        return take rows
''')
    modes('''module app
from source import open_rows
@entry
function main() -> ExitStatus:
    with val rows = open_rows():
        match rows.next():
            case Some(Ok(line)):
                assert line == "data"
            case None | Some(Err(_)):
                return ExitStatus(1)
    return ExitStatus(0)
''', [(b"name\ndata\n",)])
    subprocess.run([cli, "build", "--session", source, split], input=b":quit\n",
                   capture_output=True, check=True, timeout=25)
    run([split], b"name\ndata\n")

    factory = '''function open_rows() -> Reader[Text]:
    with val rows = stdin.lines():
        return take rows
'''
    for code, program in [
        ("E_ACCESS", factory + "ignore open_rows()"),
        ("E_ACCESS", factory + "val leak = open_rows()"),
        ("E_ACCESS", factory + "val f = open_rows"),
        ("E_ACCESS", "function bad(inout rows: Reader[Text]) -> Reader[Text]:\n    return take rows"),
        ("E_ACCESS", "function bad() -> Reader[Text]:\n    with val rows = stdin.lines():\n        return rows"),
        ("E_ACCESS", "function bad() -> Reader[Text]:\n    with val rows = stdin.lines():\n        with val n = enumerate(inout rows):\n            return take rows"),
        ("E_TYPE", "function bad() -> Reader[Bytes]:\n    with val rows = stdin.lines():\n        return take rows"),
        ("E_ACCESS", "function bad() -> Int:\n    with val rows = stdin.lines():\n        return take rows"),
    ]:
        source.write_text(program + "\n")
        result = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        if result.returncode != 1 or f"error[{code}]".encode() not in result.stderr:
            raise AssertionError((program, result))

    source.write_text(factory)
    for mode in ("run", "jit", "emit-ir"):
        result = subprocess.run([cli, mode, source, "open_rows"], capture_output=True, timeout=10)
        assert result.returncode == 1 and b"error[E_ABI]" in result.stderr, result

    # More transfers than the descriptor budget. Exercise ordinary return
    # and propagation of a read error through ? on each iteration.
    valid, invalid = root / "valid.txt", root / "invalid.txt"
    valid.write_bytes(b"a\nb\n")
    invalid.write_bytes(b"\xff\n")
    source.write_text(f'''function open_file(path: Text) -> Reader[Text]:
    with val outer = files.lines("{valid}"):
        with val rows = files.lines(path):
            return take rows

function first(path: Text) -> Result[Option[Text], FileError]:
    with val lines = open_file(path):
        match lines.next():
            case Some(result):
                return Ok(Some(result?))
            case None:
                return Ok(None)

for n in range(0, 256):
    match first("{valid}"):
        case Ok(Some(line)):
            assert line == "a"
        case _:
            assert false
    match first("{invalid}"):
        case Err(FileError.InvalidUtf8(_)):
            pass
        case _:
            assert false
''')
    run([cli, "build", source, app])

    def limit_descriptors():
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        if soft == resource.RLIM_INFINITY or soft > 48:
            resource.setrlimit(resource.RLIMIT_NOFILE, (48, hard))

    for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
        result = subprocess.run(command, capture_output=True, timeout=25, preexec_fn=limit_descriptors)
        if result.returncode or result.stdout or result.stderr:
            raise AssertionError((command, result))

    # The same Reader[Text] result can preserve either underlying mode.
    modes('''function choose(lines: Bool) -> Reader[Text]:
    if lines:
        with val s = stdin.lines():
            return take s
    with val s = stdin.text_chunks(2):
        return take s

with val a = choose(true):
    match a.next():
        case Some(Ok(line)):
            assert line == "hello"
        case _:
            assert false
with val b = choose(false):
    match b.next():
        case Some(Ok(part)):
            assert part == "ab"
        case _:
            assert false
''', [(b"hello\nabcd\n",)])

    # Retain the middle reader. A defer still sees its original file,
    # and the caller's own reader is outside the callee's cleanup stack.
    outer = root / "outer.txt"
    outer.write_bytes(b"outer\n")
    modes(f'''function selected(path: Text) -> Reader[Text]:
    with val first = files.lines(path):
        defer:
            match first.next():
                case Some(Ok(line)):
                    assert line == "outer"
                case _:
                    assert false
        with val second = files.chunks(path, 1):
            with val third = stdin.lines(max_bytes = 4):
                ignore third.next()
                with val fourth = files.lines(path):
                    return take third

with val before = files.lines("{outer}"):
    with val rows = selected("{outer}"):
        match rows.next():
            case Some(Ok(line)):
                assert line == "abc"
            case _:
                assert false
    match before.next():
        case Some(Ok(line)):
            assert line == "outer"
        case _:
            assert false
with val more = stdin.lines():
    match more.next():
        case Some(Ok(line)):
            assert line == "rest"
        case _:
            assert false
''', [(b"h\nabc\nrest\n",)])

    # Either branch can select its own owner. In the first call, closing
    # stdin under the returned file must leave the buffered suffix intact.
    modes(f'''function choose(path: Text, file: Bool) -> Reader[Text]:
    with val first = stdin.lines():
        with val second = files.lines(path):
            if file:
                ignore first.next()
                return take second
            return take first

with val file = choose("{outer}", true):
    with val rest = choose("{outer}", false):
        match rest.next():
            case Some(Ok(line)):
                assert line == "tail"
            case _:
                assert false
    match file.next():
        case Some(Ok(line)):
            assert line == "outer"
        case _:
            assert false
''', [(b"header\ntail\n",)])

    # The outer source can also be the temporary stream of a for loop.
    modes(f'''function first_file(path: Text) -> Reader[Bytes]:
    for row in files.lines(path):
        ignore row
        with val chunks = files.chunks(path, 2):
            ignore chunks.next()
            return take chunks
    with val empty = files.chunks(path, 2):
        return take empty

with val selected = first_file("{outer}"):
    match selected.next():
        case Some(Ok(data)):
            assert data == b"te"
        case _:
            assert false
''', [(b"",)])

    # Only the marker triggers selection. An error after selection must
    # not mix the backup with the already emitted candidate data.
    candidate, backup = root / "candidate", root / "backup"
    backup.write_bytes(b"old\n")
    feed = Path(example).with_name("select_feed.lsyn")
    run([cli, "build", feed, app])
    for command in ([cli, "start", feed], [cli, "start-jit", feed], [app]):
        candidate.unlink(missing_ok=True)
        args = [*command, candidate, backup]
        run(args, out=b"old\n")
        candidate.write_bytes(b"# staging\nunfinished\n")
        run(args, out=b"old\n")
        candidate.write_bytes(b"# ready\nnew\n")
        run(args, out=b"new\n")
        candidate.write_bytes(b"# ready\nnew\n\xff\n")
        run(args, status=1, out=b"new\n", err=b"Cannot read selected feed\n")
    candidate.write_bytes(b"")
    subprocess.run([cli, "build", "--session", feed, split], input=b":quit\n",
                   capture_output=True, check=True, timeout=25)
    run([split, candidate, backup], out=b"old\n")
