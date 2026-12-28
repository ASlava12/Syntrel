"""Unicode field boundaries and CTest stream aggregation in all execution modes."""
from pathlib import Path
import itertools
import subprocess
import sys
import tempfile

cli, source = sys.argv[1:]


def commands(program, *limits):
    exe = root / "app"
    subprocess.run([cli, "build", *limits, program, exe], timeout=30, check=True)
    return [[cli, mode, *limits, program] for mode in ("start", "start-jit")] + [[exe]]


def run(cmd, data, expected, status=0, error=b""):
    result = subprocess.run(cmd, input=data, capture_output=True, timeout=30)
    assert (result.returncode, result.stdout, result.stderr) == (status, expected, error), result


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    probe = root / "fields.lsyn"
    mixed = Path(__file__).parent / "fixtures" / "projection_inputs.lsyn"
    for cmd in commands(mixed):
        run(cmd, b"", b"")
    # Three references travel together at each call. Check both the
    # incoming batch limit and the peak when reading the longest field.
    probe.write_text("""struct Fields:
    method: Text
    host: Text
    path: Bytes

function size(fields: Fields) -> UInt[64]:
    return fields.method.byte_length() + fields.host.byte_length() + fields.path.byte_length()
val fields = Fields("GET", "alpha.test", b"/")
for i in range(0, 100):
    assert size(fields) == 14
assert fields.host == "alpha.test"
""")
    for cmd in commands(probe, "--blob-live-bytes", "38"):
        run(cmd, b"", b"")
    for cmd in commands(probe, "--blob-live-bytes", "27"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"live payload budget exhausted" in result.stderr, result
    # A final projection of an owned parameter transfers one occurrence,
    # including inside a callback. The other parameter must still be released.
    probe.write_text("""struct Pair:
    first: Text
    last: Text

function select(pair: Pair, extra: Text) -> Text:
    return pair.last

function invoke(pair: Pair, f: (Pair) -> Text effects []) -> Text:
    return f(pair)

for i in range(0, 100):
    assert select(Pair("a", "bbbb"), "c").byte_length() == 4
    assert invoke(Pair("xy", "zzzz"), p => p.last).byte_length() == 4
    assert "123456".byte_length() == 6
""")
    for cmd in commands(probe, "--blob-live-bytes", "6"):
        run(cmd, b"", b"")
    for cmd in commands(probe, "--blob-live-bytes", "5"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"live payload budget exhausted" in result.stderr, result
    # A loan cannot be consumed, and the same field can still be read again.
    probe.write_text("""struct Pair:
    first: Text
    last: Text

function select(borrow pair: Pair) -> Text:
    return pair.last

val pair = Pair("xy", "zzzz")
assert select(pair) == pair.last
""")
    for cmd in commands(probe, "--blob-live-bytes", "6"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"live payload budget exhausted" in result.stderr, result
    for cmd in commands(probe, "--blob-live-bytes", "14"):
        run(cmd, b"", b"")
    # The two operands of a field update can have independent last uses.
    row = """struct Row:
    var key: Text
    data: Text
    invariant key.byte_length() <= 3
"""
    updates = [(11, """var row = Row("old", "12345")
row.key = "new"
row.key = "end"
assert row.data.byte_length() == 5
""")]
    for keep_row, keep_key, limit in [(True, True, 17), (False, True, 11),
                                      (True, False, 14), (False, False, 9)]:
        program = """var row = Row("x", "12345")
val k = "new"
val old = row
row.key = k
"""
        if keep_row:
            program += "assert old.key.byte_length() == 1\n"
        if keep_key:
            program += "assert k.byte_length() == 3\n"
        updates.append((limit, program + "assert row.key.byte_length() == 3\n"))
    for limit, program in updates:
        probe.write_text(row + program)
        for cmd in commands(probe, "--blob-live-bytes", str(limit)):
            run(cmd, b"", b"")
        for cmd in commands(probe, "--blob-live-bytes", str(limit-1)):
            result = subprocess.run(cmd, capture_output=True, timeout=30)
            assert result.returncode and b"live payload budget exhausted" in result.stderr, result

    # Several owners can reference the same storage, including the old key.
    probe.write_text(row + """val shared_key = "cat"
var row = Row(shared_key, shared_key)
row.key = shared_key
assert shared_key == row.key
row.key = "dog"
assert row.data == "cat"
assert row.key == "dog"
""")
    for cmd in commands(probe):
        run(cmd, b"", b"")
    probe.write_text(row + 'var row = Row("x", "12345")\nrow.key = "oops"\n')
    for cmd in commands(probe, "--blob-live-bytes", "10"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"E_INVARIANT" in result.stderr, result

    # A rejected checked constructor releases only the consumed fields.
    for limit, program in ((5, '''distinct type Label = Text
val s = "hello"
val t = Label(s)
assert (t as Text).byte_length() == 5
'''), (5, '''distinct type Label = Text
struct Tag:
    name: Text
    invariant name.byte_length() <= 4
ignore Tag.try_create("abcde")
ignore Label.try_create("12345")
'''), (5, '''struct Pair:
    first: Text
    last: Text
    invariant last.byte_length() <= 1
val s = "abc"
ignore Pair.try_create(s, "xy")
assert s.byte_length() == 3
ignore "zz"
'''), (8, '''struct Pair:
    first: Text
    last: Text
    invariant last.byte_length() <= 2
val s = "abc"
ignore Pair.try_create(s, "xy")
assert s.byte_length() == 3
''')):
        probe.write_text(program)
        for cmd in commands(probe, "--blob-live-bytes", str(limit)):
            run(cmd, b"", b"")
        for cmd in commands(probe, "--blob-live-bytes", str(limit-1)):
            result = subprocess.run(cmd, capture_output=True, timeout=30)
            assert result.returncode and b"live payload budget exhausted" in result.stderr, result

    probe.write_text('''distinct type Label = Text
distinct type Positive = Int where value > 0
distinct type Words = List[Text]
val original = ["alpha", "beta"]
val wrapped = Words(original)
val words = wrapped as List[Text]
assert words[0] == "alpha"
assert words[1] == "beta"
struct Pair:
    first: Text
    last: Text
    invariant last.byte_length() <= 3
val s = "abc"
val label = Label(s)
val name = label as Text
assert (label as Text) == s
assert name == s
assert match Pair.try_create(s, "xyz"):
    case Ok(pair):
        pair.first == s and pair.last == "xyz"
    case _:
        false
assert Pair.try_create(s, "abcd").is_err()
assert s == "abc"
assert Positive.try_create(0).is_err()
assert (Positive(123456789012345678901234567890) as Int) == 123456789012345678901234567890
''')
    for cmd in commands(probe):
        run(cmd, b"", b"")

    probe.write_text("""distinct type Positive = Int where value > 0
val n = -123456789012345678901234567890
ignore Positive(n)
""")
    for cmd in commands(probe):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"E_CONSTRAINT" in result.stderr, result

    spaces = [c for c in range(0x3100) if chr(c).isspace() and c not in (28, 29, 30, 31)]
    assert len(spaces) == 25
    literal = "".join(f"\\u{{{c:x}}}" for c in spaces)
    probe.write_text(r'''from std import text, list
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val s = "  猫　🌳 "
    assert s.trim_byte_range() == (2 as UInt[64], 12 as UInt[64])
    assert s.next_field_byte_range(0) == Some((2 as UInt[64], 5 as UInt[64]))
    assert s.next_field_byte_range(3) == None
    assert s.next_field_byte_range(5) == Some((8 as UInt[64], 12 as UInt[64]))
    assert s.next_field_byte_range(12) == None
    assert s.next_field_byte_range(18446744073709551615) == None
    assert s.prev_field_byte_range(0) == None
    assert s.prev_field_byte_range(2) == None
    assert s.prev_field_byte_range(4) == None
    assert s.prev_field_byte_range(8) == Some((2 as UInt[64], 5 as UInt[64]))
    assert s.prev_field_byte_range(10) == None
    assert s.prev_field_byte_range(s.byte_length()) == Some((8 as UInt[64], 12 as UInt[64]))
    assert s.prev_field_byte_range(~0) == None
    assert "foo".prev_field_byte_range(2) == Some((0 as UInt[64], 2 as UInt[64]))
    assert text.trim(s) == "猫　🌳"
    assert s.trim() == text.trim(s)
    assert "".trim() == ""
    assert "　 ".trim() == ""
    assert " x\0猫  y　".trim() == "x\0猫  y"
    assert "\u{feff} x \u{200b}".trim() == "\u{feff} x \u{200b}"
    assert text.trim("　 ") == ""
    assert list.collect(text.split_whitespace("")).is_empty()
    assert list.collect(text.split_whitespace("  \t\r\n")).is_empty()
    val words = text.split_whitespace(s)
    assert list.collect_up_to(words, 1) == ["猫"]
    assert list.collect(words) == ["猫", "🌳"]
    val padding = "PADDING"
    assert list.collect(text.split_whitespace_n(s, 0)).is_empty()
    assert list.collect(text.split_whitespace_n("", 1)).is_empty()
    assert list.collect(text.split_whitespace_n(padding, 1)).is_empty()
    assert list.collect(text.split_whitespace_n(s, 1)) == ["猫　🌳 "]
    assert list.collect(text.split_whitespace_n(s, 2)) == ["猫", "🌳 "]
    assert list.collect(text.split_whitespace_n(s, 3)) == ["猫", "🌳"]
    assert list.collect(text.split_whitespace_n(s, ~0)) == list.collect(words)
    assert list.collect(text.rsplit_whitespace_n(s, 0)).is_empty()
    assert list.collect(text.rsplit_whitespace_n("", 1)).is_empty()
    assert list.collect(text.rsplit_whitespace_n(padding, 1)).is_empty()
    assert list.collect(text.rsplit_whitespace_n(s, 1)) == [s.slice_bytes(0, 12).value_or("")]
    assert list.collect(text.rsplit_whitespace_n(s, 2)) == ["🌳", s.slice_bytes(0, 5).value_or("")]
    assert list.collect(text.rsplit_whitespace_n(s, 3)) == ["🌳", "猫"]
    assert list.collect(text.rsplit_whitespace(s)) == ["🌳", "猫"]
    val raw = padding + "cat" + padding + "🌳\0\u{200b}" + padding + "tail" + padding
    val limited: text.SplitWhitespaceN = text.split_whitespace_n(raw, count = 2)
    val backward: text.RSplitWhitespace = text.rsplit_whitespace_n(raw, count = 2)
    if case Some(("tail", rest)) = backward.next():
        val head = padding + "cat" + padding + "🌳\0\u{200b}"
        assert list.collect(rest) == [head]
        if case Some((field, done)) = rest.next():
            assert field == head and done.next().is_none()
        else:
            assert false
    else:
        assert false
    if case Some(("cat", rest)) = limited.next():
        val tail = "🌳\0\u{200b}" + padding + "tail" + padding
        assert list.collect(rest) == [tail]
        assert list.collect(rest) == [tail]
        if case Some((field, done)) = rest.next():
            assert field == tail and done.next().is_none()
        else:
            assert false
    else:
        assert false
    assert padding.trim().is_empty()
    assert (padding + "🌳" + padding).trim() == "🌳"
    for row in stdin.lines():
        match row:
            case Ok(line):
                for part in text.split_whitespace(line):
                    stdout.write_line(part)?
                for part in text.rsplit_whitespace(line):
                    stdout.write_line(part)?
                for part in text.split_whitespace_n(line, 3):
                    stdout.write_line(part)?
                for part in text.rsplit_whitespace_n(line, 3):
                    stdout.write_line(part)?
            case Err(_):
                return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
'''.replace('PADDING', literal))
    # LF also frames input records. Keep embedded CR and NUL in the corpus.
    mixed_spaces = "".join("猫" + chr(c)*2 + "🌳\0\u200b" + chr(c) for c in spaces)
    rows = mixed_spaces.split("\n")
    rows += [f"  猫{chr(c)*2}🌳\0\u200b{chr(c)}test  x  " for c in spaces if c != 10]
    rows += ["", "  ", "one", " one  two ", "three four five "]
    payload = "\n".join(rows).encode()
    expected = []
    for line in rows:
        expected.extend(line.split())
        expected.extend(line.split()[::-1])
        expected.extend(line.split(None, 2))
        expected.extend(line.rsplit(None, 2)[::-1])
    for cmd in commands(probe):
        run(cmd, payload, ("\n".join(expected) + "\n").encode())
    probe.write_text(r'''@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val frames = b"x\r\n\r\n\r\n"
    assert frames.find(b"\r\n\r\n", 2) == Some(3 as UInt[64])
    assert frames.rfind(b"\r\n\r\n", 6) == Some(1 as UInt[64])
    assert frames.find(b"\r\n\r\n", 4) == None
    assert frames.rfind(b"\r\n\r\n", 4) == None
    assert b"aaaab".find(b"ba") == None
    assert b"aaaab".find(b"baaa") == None
    assert "aaa".split_once("aa") == Some(("", "a"))
    assert "aaa".rsplit_once("aa") == Some(("a", ""))
    assert "雪🌳雪🌳".rsplit_once("🌳") == Some(("雪🌳雪", ""))
    assert "a\0б\0в".split_once("\0") == Some(("a", "б\0в"))
    assert "🌳".split_once("🌳") == Some(("", ""))
    assert "x".rsplit_once("") == None
    assert "".split_once("a") == None
    assert "e\u{301}".split_once("é") == None
    assert "".ascii_lower() == ""
    assert "".eq_ignore_ascii_case("")
    assert not "A".eq_ignore_ascii_case("aa")
    assert not "A@".eq_ignore_ascii_case("a`")
    assert not "Ä".eq_ignore_ascii_case("ä")
    assert not "Σ".eq_ignore_ascii_case("σ")
    assert not "ß".eq_ignore_ascii_case("ss")
    assert not "A\u{0}B".eq_ignore_ascii_case("a\u{0}c")
    for row in stdin.lines():
        match row:
            case Ok(line):
                val lower = line.ascii_lower()
                assert line.eq_ignore_ascii_case(lower)
                assert lower.eq_ignore_ascii_case(line)
                assert lower == lower.ascii_lower()
                stdout.write_line(lower)?
            case Err(_):
                return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
''')
    data = bytes(c for c in range(128) if c not in (10, 13))
    data += "ÄΣß🌳ABC猫İZ".encode()
    data = b"".join(b"A"*n + data + b"Z\n" for n in (0, 15, 16, 31, 32, 63, 64, 4096))
    for cmd in commands(probe):
        run(cmd, data, data.lower())
    # All ASCII pairs, including control bytes and punctuation adjacent to letters.
    keys = [f'"\\u{{{i:x}}}"' for i in range(128)]
    program = ["for key in [" + ", ".join(keys) + "]:", "    val lower = key.ascii_lower()"]
    for i, key in enumerate(keys):
        folded = keys[ord(chr(i).lower())]
        program.append(f"    assert key.eq_ignore_ascii_case({key}) == (lower == {folded})")
    probe.write_text("\n".join(program) + "\n")
    for cmd in commands(probe):
        run(cmd, b"", b"")

    # Exact word tails, UTF-8, embedded zero, and the long-key runtime path.
    program = []
    for n in [*range(34), 64, 4096]:
        key = ("猫\\0" + "A"*(n-4)) if n >= 4 else "A"*n
        program.append(f'val key{n} = "{key.lower()}"')
        program.append(f'assert "{key}".eq_ignore_ascii_case(key{n})')
        program.append(f'assert key{n} == "{key.lower()}"')
        program.append(f'assert "{key}x" != key{n}')
        if n and n != 4:
            program.append(f'assert key{n} != "{key}"')
        raw = r"\xff" * n
        program.append(f'val raw{n} = b"{raw}"')
        program.append(f'assert b"{raw}" == raw{n}')
        if n:
            program.append(f'assert raw{n} != b"{raw[:-4]}x"')
        program.append(f'assert not key{n}.eq_ignore_ascii_case("{key}x")')
        if n and n != 4:
            program.append(f'assert not key{n}.eq_ignore_ascii_case("{key[:-1]}x")')
    probe.write_text("\n".join(program) + "\n")
    for cmd in commands(probe):
        run(cmd, b"", b"")
    for n in [4, 33]:
        probe.write_text(f"""val key = "{'a'*n}"
assert key.eq_ignore_ascii_case("{'A'*n}")
assert "{'A'*n}".eq_ignore_ascii_case(key)
assert key == "{'a'*n}"
assert "{'A'*n}" != key
""")
        for cmd in commands(probe, "--blob-live-bytes", str(n)):
            run(cmd, b"", b"")
    # Direct byte access must use the current range even after allocation
    # reuse. Exercise a shared slice and indices beyond a machine word.
    probe.write_text(r"""function verify(b: Bytes, i: Int, expected: Option[UInt[8]]):
    assert b.get(i) == expected
    if case Some(x) = expected:
        assert b[i] == x

@entry
function main():
    val raw = b"\x00\xffz"
    verify(raw, -18446744073709551616, None)
    verify(raw, 18446744073709551616, None)
    verify(raw, -1, None)
    verify(raw, 0, Some(0))
    verify(raw, 1, Some(255))
    verify(raw, 3, None)
    verify(b"", 0, None)
    var data = b"ab"
    for i in range(0, 16):
        data = data + data
    val part = data[1:131071]
    data = b""
    verify(part, 0, Some(98))
    verify(part, 131069, Some(97))
    verify(part, 131070, None)
    for i in range(1, 128):
        data = raw + data
        verify(data, i * 3 - 2, Some(255))
        verify(data, i * 3, None)
""")
    for cmd in commands(probe):
        run(cmd, b"", b"")
    subprocess.run([cli, "build", "-O2", probe, root / "optimized"], check=True, timeout=30)
    run([root / "optimized"], b"", b"")
    # Match literals do not add another live payload. Keep the subject
    # temporary so there is no second binding across the branch.
    probe.write_text(r"""function read(inout calls: Int) -> Bytes:
    calls += 1
    return b"\xffA\x00"

var calls = 0
assert b"\xffA\x00" == read(inout calls)
assert read(inout calls) != b"\xffa\x00"
assert calls == 2
match read(inout calls):
    case b"\xffa\x00":
        assert false
    case b"\xffA\x00":
        pass
    case _:
        assert false
assert calls == 3
match "GET":
    case "get":
        assert false
    case "GET":
        pass
    case _:
        assert false
""")
    for cmd in commands(probe, "--blob-live-bytes", "3"):
        run(cmd, b"", b"")
    # Last-use UTF-8 conversion keeps a single charged handle, including
    # empty payloads. An invalid suffix frees the owner before the next value.
    for literal, size in [(r'"猫\0🌳"', 8), ('""', 1)]:
        probe.write_text(f"""function roundtrip() -> Result[Text, EncodingError]:
    return {literal}.encode_utf8().decode_utf8()
ignore roundtrip()
""")
        for cmd in commands(probe, "--blob-live-bytes", str(size)):
            run(cmd, b"", b"")
    probe.write_text(r"""val decoded = b"ok\xf0\x9f".decode_utf8()
val replacement = "abcd"
assert replacement.byte_length() == 4
match decoded:
    case Err(EncodingError.InvalidUtf8(offset)):
        assert offset == 2
    case _:
        assert false
""")
    for cmd in commands(probe, "--blob-live-bytes", "4"):
        run(cmd, b"", b"")
    # Outgoing edges and ordinary aliases must retain the original value.
    for literal, call in [('"abcd"', 'encode_utf8'), ('b"abcd"', 'decode_utf8')]:
        probe.write_text(f"""val source = {literal}
val converted = source.{call}()
assert source.byte_length() == 4
ignore converted
""")
        for cmd in commands(probe, "--blob-live-bytes", "7"):
            result = subprocess.run(cmd, capture_output=True, timeout=30)
            assert result.returncode and b"live payload budget exhausted" in result.stderr, result
        for cmd in commands(probe, "--blob-live-bytes", "8"):
            run(cmd, b"", b"")
    probe.write_text(r"""function choose(flag: Bool) -> Bytes:
    val input = b"ok\xff"
    val result = input.decode_utf8()
    if flag:
        ignore result
        return input
    return result.value_or("fallback").encode_utf8()
assert choose(true) == b"ok\xff"
assert choose(false) == b"fallback"
""")
    for cmd in commands(probe):
        run(cmd, b"", b"")

    # Native Bytes patterns preserve arbitrary octets on both sides.
    probe.write_text(r"""const CUT = b"\xff\x00\x80".split_once(b"\x00")
function verify(data: Bytes, sep: Bytes, first: Option[(Bytes, Bytes)], last: Option[(Bytes, Bytes)], prefix: Option[Bytes], suffix: Option[Bytes], same: Bool):
    assert data.split_once(sep) == first
    assert data.rsplit_once(sep) == last
    assert data.starts_with(sep) == prefix.is_some()
    assert data.ends_with(sep) == suffix.is_some()
    assert data.strip_prefix(sep) == prefix
    assert data.strip_suffix(sep) == suffix
    assert data.contains(sep) == (sep.is_empty() or first.is_some())
    assert data.eq_ignore_ascii_case(sep) == same
    assert data.eq_ignore_ascii_case(sep, 0, data.byte_length()) == same
    assert (b"!" + data + b"!").eq_ignore_ascii_case(sep, 1, data.byte_length() + 1) == same
    assert b"!ab!".eq_ignore_ascii_case(sep, 1, 3) == b"ab".eq_ignore_ascii_case(sep)
    assert not data.eq_ignore_ascii_case(sep, 0, ~0)

const MATCH = b"XhOsT:".eq_ignore_ascii_case(b"Host", 1, 5)
function offset(inout calls: UInt[64]) -> UInt[64]:
    calls += 1
    return calls

@entry
function main():
    assert CUT == Some((b"\xff", b"\x80"))
    assert b"\xc3\xa9".split_once(b"\xa9") == Some((b"\xc3", b""))
    assert b"aaa".rsplit_once(b"aa") == Some((b"a", b""))
    assert b"\x00a\xff".strip_prefix(b"\x00") == Some(b"a\xff")
    assert b"\xff".strip_suffix(b"\xff") == Some(b"")
    assert b"a\xff".ends_with(b"\xff") and b"\xff".starts_with(b"")
    assert b"a\x00\x80".contains(b"\x00\x80")
    assert b"\xffA\x00".eq_ignore_ascii_case(b"\xffa\x00")
    assert not b"\xc0".eq_ignore_ascii_case(b"\xe0")
    assert MATCH
    var calls: UInt[64] = 0
    assert b"!A".eq_ignore_ascii_case(b"a", offset(inout calls), offset(inout calls))
    assert calls == 2
    assert b"!A".eq_ignore_ascii_case(b"", 2, 2)
    assert not b"!A".eq_ignore_ascii_case(b"", 3, 3)
    assert not b"!A".eq_ignore_ascii_case(b"", 2, 1)
    assert not b"!A".eq_ignore_ascii_case(b"a", ~0, 0)
    assert not b"!A".eq_ignore_ascii_case(b"A", 1, 3)
    assert not b"!A".eq_ignore_ascii_case(b"!a", 1, 2)
    assert not b"!@[".eq_ignore_ascii_case(b"`{", 1, 3)
    assert b"!\xffA\x00".eq_ignore_ascii_case(b"\xffa\x00", 1, 4)
    assert b"!AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA".eq_ignore_ascii_case(b"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1, 34)
    assert not b"!A".eq_ignore_ascii_case(b"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1, 34)
    var n: UInt[8] = 0
    while true:
        val byte = array.fill(n, 1).to_bytes()
        assert (b"!" + byte).eq_ignore_ascii_case(b"A", 1, 2) == (n == 65 or n == 97)
        assert byte.eq_ignore_ascii_case(b"A") == (n == 65 or n == 97)
        assert b"\xff".eq_ignore_ascii_case(byte) == (n == 255)
        if n == 255:
            break
        n += 1
""")
    def binary(data):
        return 'b"' + ''.join(f'\\x{b:02x}' for b in data) + '"'

    samples = [b"", b"\0", b"\xff", b"\xc3\xa9", b"\xa9", b"aba", b"ababa",
               b"X\0\xff", b"x\0\xff", b"\xff\0\xff", b"Z"*33, b"z"*33]
    with probe.open("a") as out:
        for data, sep in itertools.product(samples, repeat=2):
            def pair(parts):
                return ("Some((" + binary(parts[0]) + ", " + binary(parts[1]) + "))"
                        if len(parts) == 2 else "None")
            args = [binary(data), binary(sep), pair(data.split(sep, 1) if sep else []),
                    pair(data.rsplit(sep, 1) if sep else []),
                    f"Some({binary(data[len(sep):])})" if data.startswith(sep) else "None",
                    f"Some({binary(data[:len(data)-len(sep)])})" if data.endswith(sep) else "None",
                    str(data.lower() == sep.lower()).lower()]
            out.write(f"    verify({', '.join(args)})\n")
    for cmd in commands(probe):
        run(cmd, b"", b"")

    # Match the byte oracle only at UTF-8 scalar boundaries, including for "".
    probe.write_text(r"""const LEFT = "яabaaba".find_byte_offset("aba")
const RIGHT = "яabaaba".rfind_byte_offset("aba")
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    assert LEFT == Some(2 as UInt[64]) and RIGHT == Some(5 as UInt[64])
    assert "".find_byte_offset("") == Some(0 as UInt[64])
    assert "".rfind_byte_offset("") == Some(0 as UInt[64])
    assert "猫a".find_byte_offset("a", 1) == None
    assert "a猫".rfind_byte_offset("a", 2) == None
    assert "x".find_byte_offset("", 18446744073709551615) == None
    assert "x".rfind_byte_offset("", 18446744073709551615) == None
    val value = "a\0б猫🌳e\u{301}猫猫猫"
    for pattern in ["", "a", "\0", "б", "猫", "猫猫", "🌳", "e\u{301}", "é", "末"]:
        for i in range(0 as UInt[64], value.byte_length() + 2):
            for hit in [value.find_byte_offset(pattern, i), value.rfind_byte_offset(pattern, i)]:
                match hit:
                    case Some(at):
                        assert value.slice_bytes(at, at + pattern.byte_length()) == Some(pattern)
                        stdout.write_line(f"{at}")?
                    case None:
                        stdout.write_line("-1")?
    return Ok(ExitStatus(0))
""")
    raw = "a\0б猫🌳e\u0301猫猫猫".encode()
    expected = []
    for pattern in ["", "a", "\0", "б", "猫", "猫猫", "🌳", "e\u0301", "é", "末"]:
        for i in range(len(raw) + 2):
            if i > len(raw) or (i < len(raw) and raw[i] & 0xc0 == 0x80):
                expected.extend([-1, -1])
            else:
                expected.extend([raw.find(pattern.encode(), i), raw.rfind(pattern.encode(), 0, i)])
    for cmd in commands(probe):
        run(cmd, b"", "".join(f"{n}\n" for n in expected).encode())
    # Every pair of boundaries, including empty ranges inside a UTF-8 scalar.
    probe.write_text(r"""const CUT = "a猫🌳".slice_bytes(1, 4)
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    assert CUT == Some("猫")
    assert "".slice_bytes(0, 0) == Some("")
    assert "abc".slice_bytes(0, 18446744073709551615) == None
    assert "abc".slice_bytes(18446744073709551615, 2) == None
    val value = "a\0б猫🌳e\u{301}"
    for i in range(0 as UInt[64], value.byte_length() + 2):
        for j in range(0 as UInt[64], value.byte_length() + 2):
            match value.slice_bytes(i, j):
                case Some(field):
                    stdout.write_line("+" + field)?
                case None:
                    stdout.write_line("-")?
    return Ok(ExitStatus(0))
""")
    raw = "a\0б猫🌳e\u0301".encode()
    boundaries = {i for i, b in enumerate(raw) if b & 0xc0 != 0x80} | {len(raw)}
    expected = b"".join((b"+" + raw[i:j] if i <= j and i in boundaries and j in boundaries else b"-") + b"\n"
                        for i, j in itertools.product(range(len(raw) + 2), repeat=2))
    for cmd in commands(probe):
        run(cmd, b"", expected)
    probe.write_text('assert "a猫".slice_bytes(2, 2).is_none()\n')
    for cmd in commands(probe, "--blob-live-bytes", "4"):
        run(cmd, b"", b"")
    probe.write_text('ignore "a猫".slice_bytes(1, 4)\n')
    for cmd in commands(probe, "--blob-live-bytes", "6"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"live payload budget exhausted" in result.stderr, result
    # Charge the input and result, including one unit for an empty payload.
    for raw, trimmed in [("ABC", "ABC"), (" x　", "x"), ("　", ""), ("", "")]:
        limit = sum(max(1, len(v.encode())) for v in (raw, trimmed))
        probe.write_text(f'''@entry
function main() -> Result[ExitStatus, ConsoleError]:
    stdout.write_line("{raw}".trim())?
    return Ok(ExitStatus(0))
''')
        for cmd in commands(probe, "--blob-live-bytes", str(limit)):
            run(cmd, b"", trimmed.encode() + b"\n")
        for cmd in commands(probe, "--blob-live-bytes", str(limit-1)):
            result = subprocess.run(cmd, capture_output=True, timeout=30)
            assert result.returncode and not result.stdout and b"live payload budget exhausted" in result.stderr, result
    # Only the receiver is charged on a miss or a scalar result.
    # All eleven receivers share one block and reuse the same six-byte budget.
    probe.write_text(r"""assert "abcdef".find_byte_offset("b").is_some()
assert "abcdef".rfind_byte_offset("a", 3).is_some()
assert "abcdef".starts_with("abc")
assert "abcdef".ends_with("ef")
assert "abcdef".contains("d")
assert "abcdef".strip_prefix("z") == None
assert "abcdef".strip_suffix("g") == None
assert "abcdef".split_once("zzz") == None
assert "abcdef".rsplit_once("") == None
assert b"abc\x00\xffz".find(b"\x00\xff", 2) == Some(3 as UInt[64])
assert b"abc\x00\xffz".rfind(b"\x00\xff", 4) == None
""")
    for cmd in commands(probe, "--blob-live-bytes", "6"):
        run(cmd, b"", b"")
    for cmd in commands(probe, "--blob-live-bytes", "5"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"live payload budget exhausted" in result.stderr, result
    # Revisit the same release positions on every loop iteration. A suspended
    # caller must keep the original argument alive until its borrower returns.
    probe.write_text("""function size_of(borrow value: Text) -> UInt[64]:
    return value.byte_length()

for i in range(0, 100):
    assert size_of("abcdef") == 6
    assert "ghijkl".byte_length() == 6
    assert b"mno".byte_length() == 3
""")
    for cmd in commands(probe, "--blob-live-bytes", "6"):
        run(cmd, b"", b"")
    # Value arguments can reuse the same budget as a loan on their final use.
    probe.write_text("""function size_of(value: Text) -> UInt[64]:
    return value.byte_length()

for i in range(0, 100):
    assert size_of("abcdef") == 6
    assert "ghijkl".byte_length() == 6
    assert b"mno".byte_length() == 3
""")
    for cmd in commands(probe, "--blob-live-bytes", "6"):
        run(cmd, b"", b"")
    # Operand zero is the callback. Borrowed captures follow the visible arguments
    # in the interpreter frame and must survive repeated calls.
    probe.write_text("""type Size = (Text) -> UInt[64] effects []
function size_of(value: Text) -> UInt[64]:
    return value.byte_length()

function consume(take value: Text) -> UInt[64]:
    return value.byte_length()

function apply(borrow callback: Size, value: Text) -> UInt[64]:
    return callback(value)

function offset(n: UInt[64]) -> Size:
    return value => value.byte_length() + n

val cb: Size = size_of
assert cb("abcdef") == 6
val move: (take Text) -> UInt[64] effects [] = consume
val owned = "abcdef"
assert move(take owned) == 6
val add = offset(3)
for i in range(0, 20):
    assert apply(add, "abcdef") == 9
    assert add("xyz") == 6
""")
    for cmd in commands(probe, "--blob-live-bytes", "6"):
        run(cmd, b"", b"")
    # Creating the closure peaks at 12 bytes. A loop must not hold
    # another copy of its six-byte capture alongside the temporary.
    probe.write_text("""type Counter = () -> UInt[64] effects []

function make(value: Text) -> Counter:
    return () => value.byte_length()

function repeat(counter: Counter) -> UInt[64]:
    var total: UInt[64] = 0
    for i in range(0, 100):
        total += counter() + "xyz".byte_length()
    return total

assert repeat(make("abcdef")) == 900
""")
    for cmd in commands(probe, "--blob-live-bytes", "12"):
        run(cmd, b"", b"")
    for cmd in commands(probe, "--blob-live-bytes", "11"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"live payload budget exhausted" in result.stderr, result
    # A mutable callback still needs the value selected by the branch.
    probe.write_text("""type Counter = () -> UInt[64] effects []
function make(value: Text) -> Counter:
    return () => value.byte_length()

function change(inout counter: Counter, replacement: Counter):
    if counter() < replacement():
        counter = replacement
    assert counter() == 6

var current = make("abc")
change(inout current, make("abcdef"))
assert current() == 6
change(inout current, make("x"))
assert current() == 6


function choose(counter: Counter, early: Bool) -> Counter:
    defer:
        assert counter() == 6
    if early:
        return counter
    return make("abc")

val original = make("abcdef")
val first = choose(original, true)
val second = choose(original, false)
assert first() == 6
assert second() == 3
assert original() == 6
""")
    for cmd in commands(probe):
        run(cmd, b"", b"")
    # The closure retains its Text capture even when an invocation returns it.
    probe.write_text("""type Choose = (Text, Bool) -> Text effects []
function pick(borrow saved: Text, value: Text, keep: Bool) -> Text:
    if keep:
        return saved
    return value

function factory(saved: Text) -> Choose:
    return (value, keep) => pick(saved, value, keep)

val choose = factory("captured")
for i in range(0, 20):
    assert choose("discard", true) == "captured"
    assert choose("return", false) == "return"
""")
    for cmd in commands(probe):
        run(cmd, b"", b"")
    # Mixed modes, later uses and repeated arguments retain the necessary copies.
    probe.write_text("""type Measure = (borrow Text, Text, Text) -> UInt[64] effects []
function measure(borrow first: Text, second: Text, third: Text) -> UInt[64]:
    return first.byte_length() + second.byte_length() + third.byte_length()
val cb: Measure = measure
val first = "a"
val saved = "xyz"
assert cb(first, "bb", saved) == 6
assert saved.byte_length() == 3
assert cb(first, saved, saved) == 7
assert first.byte_length() == 1
""")
    for cmd in commands(probe, "--blob-live-bytes", "10"):
        run(cmd, b"", b"")
    for cmd in commands(probe, "--blob-live-bytes", "9"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"live payload budget exhausted" in result.stderr, result
    # Earlier uses still need a separate owned parameter. Only the second call moves.
    probe.write_text("""function size_of(value: Text) -> UInt[64]:
    return value.byte_length()

val value = "abcdef"
assert size_of(value) == 6
assert size_of(value) == 6
""")
    for cmd in commands(probe, "--blob-live-bytes", "12"):
        run(cmd, b"", b"")
    for cmd in commands(probe, "--blob-live-bytes", "11"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"live payload budget exhausted" in result.stderr, result
    # Generic calls, repeated arguments, branches and list snapshots retain value semantics.
    probe.write_text("""function append_one(input: List[Text]) -> List[Text]:
    var changed = input
    changed.append("after")
    return changed

function pair(a: List[Text], b: List[Text]) -> (List[Text], List[Text]):
    return (append_one(a), b)

function identity[T](input: T) -> T:
    return input

function branch(input: Text, flag: Bool) -> Text:
    if flag:
        return identity(input)
    return input

val data = ["before"]
val result = pair(data, data)
assert result == (["before", "after"], ["before"])
assert data == ["before"]
assert append_one(data) == ["before", "after"]
assert branch("left", true) == "left"
assert branch("right", false) == "right"
assert identity(Some(("abc", "def"))) == Some(("abc", "def"))
""")
    for cmd in commands(probe):
        run(cmd, b"", b"")
    # A later use keeps the first value charged across the second allocation.
    probe.write_text("""val text = "abcdef"
assert text.byte_length() == 6
assert "123456".starts_with("123")
assert text.ends_with("def")
""")
    for cmd in commands(probe, "--blob-live-bytes", "12"):
        run(cmd, b"", b"")
    for cmd in commands(probe, "--blob-live-bytes", "11"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and b"live payload budget exhausted" in result.stderr, result
    # Compare constant patterns with the dynamic path, including empty and embedded NUL.
    program = []
    for i, pattern in enumerate(['""', '"a"', '"猫"', r'"\0"', '"aa"', r'"猫\0"', '"!"']):
        program.append(f"val p{i} = {pattern}")
        for value in ['""', '"aaa"', r'"猫\0a猫\0"']:
            for method in ["split_once", "rsplit_once", "starts_with", "ends_with", "contains",
                           "strip_prefix", "strip_suffix", "find_byte_offset", "rfind_byte_offset"]:
                program.append(f"assert {value}.{method}({pattern}) == {value}.{method}(p{i})")
    probe.write_text("\n".join(program) + "\n")
    for cmd in commands(probe):
        run(cmd, b"", b"")
    probe.write_text('''@entry
function main() -> Result[ExitStatus, ConsoleError]:
    stdout.write_line("ABC".ascii_lower())?
    return Ok(ExitStatus(0))
''')
    for cmd in commands(probe, "--blob-live-bytes", "6"):
        run(cmd, b"", b"abc\n")
    for cmd in commands(probe, "--blob-live-bytes", "5"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and not result.stdout and b"live payload budget exhausted" in result.stderr, result
    probe.write_text('''@entry
function main() -> Result[ExitStatus, ConsoleError]:
    match "a:b".split_once(":"):
        case Some((left, right)):
            stdout.write_line(left)?
            stdout.write_line(right)?
        case None:
            return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
''')
    for cmd in commands(probe, "--blob-live-bytes", "5"):
        run(cmd, b"", b"a\nb\n")
    for cmd in commands(probe, "--blob-live-bytes", "4"):
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert result.returncode and not result.stdout and b"live payload budget exhausted" in result.stderr, result
    probe.write_text('''from std import text, list
@entry
function main() -> Result[ExitStatus, FileError]:
    for row in stdin.lines():
        val line = row?
        assert list.collect_up_to(text.split_whitespace(line), 1) == ["first"]
        assert list.collect_up_to(text.split_whitespace_n(line, 3), 1) == ["first"]
        assert list.collect(text.split_whitespace_n(line, 1)) == [line]
        assert list.collect_up_to(text.rsplit_whitespace(line), 1) == ["tail"]
        assert list.collect_up_to(text.rsplit_whitespace_n(line, 3), 1) == ["tail"]
    return Ok(ExitStatus(0))
''')
    for cmd in commands(probe, "--steps", "2000", "--list-elements", "1"):
        run(cmd, b"first " + b"tail " * 10000, b"")

    # A packed line represents separator<TAB>input. Neither field contains
    # a pipe, so joining with "|" preserves every empty field in the oracle.
    probe.write_text(r'''from std import text, list, iter
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val limited: text.SplitN = text.split_n("🍏⇒x🍏⇒🍏⇒ё🍏⇒", "🍏⇒", count = 3)
    if case Some(("", rest)) = limited.next():
        assert list.collect(rest) == ["x", "🍏⇒ё🍏⇒"]
        assert list.collect(rest) == ["x", "🍏⇒ё🍏⇒"]
    else:
        assert false
    assert list.collect(text.split_n("", "", 0)).is_empty()
    assert list.collect(text.rsplit_n("a:b", ":", 0)).is_empty()
    assert list.collect(text.rsplit_n("aaa", "aa", ~0)) == ["", "a"]
    val parts: text.RSplit = text.rsplit("🍏⇒x🍏⇒🍏⇒ё🍏⇒", "🍏⇒")
    assert list.collect(parts) == ["", "ё", "", "x", ""]
    assert list.collect(parts) == ["", "ё", "", "x", ""]
    match parts.next():
        case Some(("", rest)):
            assert list.collect(rest) == ["ё", "", "x", ""]
        case _:
            assert false
    val tail = text.rsplit("2026|запуск|ok|42", "|") |> iter.limit(it, 2) |> list.collect
    assert tail == ["42", "ok"]
    for row in stdin.lines():
        match row:
            case Ok(line):
                match text.split_once(line, "\t"):
                    case Some((separator, input)):
                        for hit in [input.starts_with(separator), input.ends_with(separator), input.contains(separator)]:
                            if hit:
                                stdout.write_line("1")?
                            else:
                                stdout.write_line("0")?
                        for rest in [input.strip_prefix(separator), input.strip_suffix(separator)]:
                            match rest:
                                case Some(value):
                                    stdout.write_line("+" + value)?
                                case None:
                                    stdout.write_line("-")?
                        for pair in [input.split_once(separator), input.rsplit_once(separator)]:
                            match pair:
                                case Some((left, right)):
                                    stdout.write_line(left + "|" + right)?
                                case None:
                                    stdout.write_line("-")?
                        for n in [1 as UInt[64], 2, 3]:
                            stdout.write_line("|".join(list.collect(text.split_n(input, separator, n))))?
                            stdout.write_line("|".join(list.collect(text.rsplit_n(input, separator, n))))?
                        stdout.write_line("|".join(list.collect(text.split(input, separator))))?
                        stdout.write_line("|".join(list.collect(text.rsplit(input, separator))))?
                    case None:
                        return Ok(ExitStatus(2))
            case Err(_):
                return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
''')
    def words(n):
        return ["".join(w) for k in range(n + 1) for w in itertools.product("aб", repeat=k)]

    cases = list(itertools.product(words(3), words(5)))
    cases += [("aba", "ababa"), ("🌳⇒", "🌳⇒α🌳⇒β🌳⇒"), ("\0", "a\0\0б\0"),
              ("é", "e\u0301"), ("", "猫🌳"), ("::", ":::::"), ("ааа", "аааа")]
    data = "".join(sep + "\t" + line + "\n" for sep, line in cases).encode()
    def expected_row(sep, line):
        prefix, suffix = line.startswith(sep), line.endswith(sep)
        checks = f"{int(prefix)}\n{int(suffix)}\n{int(sep in line)}\n"
        checks += ("+" + line.removeprefix(sep) if prefix else "-") + "\n"
        checks += ("+" + line.removesuffix(sep) if suffix else "-") + "\n"
        limited = ""
        for cuts in range(3):
            limited += "|".join(line.split(sep, cuts) if sep else [line]) + "\n"
            limited += "|".join(reversed(line.rsplit(sep, cuts)) if sep else [line]) + "\n"
        if not sep or sep not in line:
            return checks + "-\n-\n" + limited + (line + "\n") * 2
        return checks + ("|".join(line.split(sep, 1)) + "\n" + "|".join(line.rsplit(sep, 1)) + "\n"
                + limited + "|".join(line.split(sep)) + "\n" + "|".join(reversed(line.rsplit(sep))) + "\n")
    expected = "".join(expected_row(sep, line) for sep, line in cases).encode()
    for cmd in commands(probe):
        run(cmd, data, expected)

    # Construct the cursor, field and remaining iterator under a budget
    # smaller than six input references, including the outer Some.
    for method, data in [("split", "ok|" + "x"*1024), ("rsplit", "x"*1024 + "|ok")]:
        probe.write_text(f"""from std import text
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val s = "{data}"
    match text.{method}(s, "|").next():
        case Some((field, _)):
            stdout.write_line(field)?
        case None:
            return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
""")
        for cmd in commands(probe, "--blob-live-bytes", "5200"):
            run(cmd, b"", b"ok\n")
    # Read only the final two fields, even with 70,000 preceding matches.
    probe.write_text('''from std import text, iter
@entry
function main() -> Result[ExitStatus, FileError]:
    for row in stdin.lines():
        var count = 0
        for field in iter.limit(text.rsplit(row?, "|"), 2):
            if count == 0:
                assert field == "42"
            else:
                assert field == "ok"
            count += 1
        assert count == 2
    return Ok(ExitStatus(0))
''')
    for cmd in commands(probe, "--steps", "2000", "--list-elements", "1"):
        run(cmd, b"old|" * 70000 + b"ok|42\n", b"")

    rows = (b"Test project /tmp/build\n  Start 1: a\n"
            b" 1/4 Test #1: a ........ Passed  0.32 sec\n"
            b" 2/4 Test #2: b ........***Failed 10.02 sec\n"
            b" 3/4 Test #3: c ........ ***Timeout 10.02 sec\n"
            b" 4/4 Test #4: d ........***Skipped  0.00 sec\n")
    for cmd in commands(source):
        run(cmd, rows, b'{"passed":1,"failed":2,"skipped":1,"slowest":"b","centiseconds":1002}\n')
        run(cmd, b"", b'{"passed":0,"failed":0,"skipped":0,"slowest":"","centiseconds":0}\n')
        run(cmd, rows.replace(b"10.02", b"xx"), b"", 2, b"Invalid test result on line 4\n")
        run(cmd, rows + b"\xff", b"", 1, b"Cannot read line 7\n")
        name = "тест  ***Failed 🌳".encode()
        for result in (b".....***Failed", b"..... ***Timeout"):
            run(cmd, b" 1/1 Test #1: " + name + b" " + result + b" 0.21 sec\r\n",
                b'{"passed":0,"failed":1,"skipped":0,"slowest":"' + name + b'","centiseconds":21}\n')
        run(cmd, b" 1/1 Test #1: ..... Passed 0.01 sec\n", b"", 2, b"Invalid test result on line 1\n")

    for expression, code in [
        ('b"a".strip_prefix("a")', b"E_TYPE"),
        ('b"a".contains("a")', b"E_TYPE"),
        ('b"a".eq_ignore_ascii_case("a")', b"E_TYPE"),
        ('b"a".eq_ignore_ascii_case(b"a", 0)', b"E_ARGUMENT"),
        ('b"a".eq_ignore_ascii_case(b"a", true, 1)', b"E_TYPE"),
        ('b"a".eq_ignore_ascii_case(b"a", 0, false)', b"E_TYPE"),
        ('"a".eq_ignore_ascii_case("a", 0, 1)', b"E_ARGUMENT"),
        ('b"a".split_once("a")', b"E_TYPE"),
        ('b"a".rsplit_once()', b"E_ARGUMENT"),
        ('b"a".split_once(separator = b"a")', b"E_ARGUMENT"),
        ('"a".starts_with()', b"E_ARGUMENT"),
        ('"a".starts_with(b"a")', b"E_TYPE"),
        ('"a".ends_with(42)', b"E_TYPE"),
        ('"a".strip_prefix(prefix = "x")', b"E_ARGUMENT"),
        ('"a".strip_suffix(1)', b"E_TYPE"),
        ('"a".contains("x", "y")', b"E_ARGUMENT"),
        ('"a".split_once()', b"E_ARGUMENT"),
        ('"a".rsplit_once(b"a")', b"E_TYPE"),
        ('"a".split_once(separator = "a")', b"E_ARGUMENT"),
        ('"a".find_byte_offset()', b"E_ARGUMENT"),
        ('"a".find_byte_offset(b"x")', b"E_TYPE"),
        ('"a".rfind_byte_offset("a", 0 as UInt[8])', b"E_TYPE"),
        ('"a".rfind_byte_offset("a", stop = 1)', b"E_ARGUMENT"),
        ('b"a".find_byte_offset("a")', b"E_NAME"),
        ('"a".slice_bytes(0)', b"E_ARGUMENT"),
        ('"a".slice_bytes(0, stop = 1)', b"E_ARGUMENT"),
        ('"a".slice_bytes(0, 1 as UInt[8])', b"E_TYPE"),
        ('b"a".slice_bytes(0, 1)', b"E_NAME"),
        ('"a".trim(1)', b"E_ARGUMENT"),
        ('b"a".trim()', b"E_NAME"),
        ('"a".ascii_lower(1)', b"E_ARGUMENT"),
        ('b"a".ascii_lower()', b"E_NAME"),
        ('"a".eq_ignore_ascii_case()', b"E_ARGUMENT"),
        ('"a".eq_ignore_ascii_case(b"a")', b"E_TYPE"),
        ('"ab".next_field_byte_range(0 as UInt[8])', b"E_TYPE"),
        ('"ab".next_field_byte_range()', b"E_ARGUMENT"),
        ('"ab".prev_field_byte_range()', b"E_ARGUMENT"),
        ('"ab".prev_field_byte_range(0 as UInt[8])', b"E_TYPE"),
        ('"ab".trim_byte_range(0)', b"E_ARGUMENT"),
        ('b"ab".trim_byte_range()', b"E_NAME"),
    ]:
        probe.write_text(f"val value = {expression}\n")
        result = subprocess.run([cli, "check", probe], capture_output=True, timeout=30)
        assert result.returncode == 1 and code in result.stderr, result

    # Bounds failures explain the units of the source, independently of
    # the result type. A Char may also come from a list of characters.
    for expression, code, hint in [
        ("s[:s.byte_length()]", b"E_INDEX", True),
        ("s[s.byte_length()]", b"E_INDEX", True),
        ("s[::0]", b"E_SLICE", False),
        ('b"abc"[0:4]', b"E_INDEX", False),
        ("[s[0]][2]", b"E_INDEX", False),
        ("[s][3]", b"E_INDEX", False),
    ]:
        probe.write_text(f'val s = "привет🌳"\nignore {expression}\n')
        messages = []
        for cmd in commands(probe):
            p = subprocess.run(cmd, capture_output=True, timeout=30)
            assert p.returncode == 1 and code in p.stderr, p
            assert (b"scalar_length()" in p.stderr) == hint, p
            if hint:
                assert b"Unicode scalars" in p.stderr and b"byte_length()" in p.stderr, p
            messages.append(p.stderr.splitlines()[0])
        assert len(set(messages)) == 1, messages

    # Valid integer bounds keep their meaning, including byte counts.
    probe.write_text('''val word = "привет🌳"
assert word[:word.scalar_length()] == word
assert word[:"ab".byte_length()] == "пр"
assert word.get(word.byte_length()) == None
assert word.try_slice(0, word.byte_length()) == Err(SequenceError.OutOfBounds)
''')
    for cmd in commands(probe):
        run(cmd, b"", b"")

    for expression, yes, no in [
        ('"x".length()', b"scalar_length()", b"count elements"),
        ('b"x".scalar_length()', b"byte_length()", b"Unicode scalars"),
        ('[1].byte_length()', b"length() to count elements", b"Unicode scalars"),
    ]:
        probe.write_text(f"ignore {expression}\n")
        p = subprocess.run([cli, "check", probe], capture_output=True, timeout=15)
        assert p.returncode == 1 and b"E_NAME" in p.stderr and yes in p.stderr and no not in p.stderr, p

    # Skip empty fields, preserve physical row numbers and reject partial totals.
    rows = Path(source).with_name("row_totals.lsyn")
    original = rows.read_text()
    assert original.count("for item in iter.filter_map(") == 1
    probe.write_text(original.replace("for item in iter.filter_map(", "for case Some(item) in iter.map("))
    for program in (rows, probe):
        for cmd in commands(program, "--list-elements", "1"):
            run(cmd, b"", b"")
            run(cmd, "  |　|\r\n+1||-1|  4\r\n0\n\n-7".encode(),
                b"2: 4 (3)\n3: 0 (1)\n5: -7 (1)\n")
            run(cmd, b"12|x|4|y\n\n5|6\n-|1\n7", b"3: 11 (2)\n5: 7 (1)\n", 2,
                b"1: InvalidSyntax\n4: InvalidSyntax\n")
            run(cmd, b"1|2\n\xff\n3", b"1: 3 (2)\n", 1, b"2: cannot read input\n")
            run(cmd, b"|" * 10000 + b"1|2", b"1: 3 (2)\n")
