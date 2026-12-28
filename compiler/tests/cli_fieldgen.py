"""Generate named field parsers and check their behavior across backends."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
standards = Path(__file__).resolve().parents[2] / "examples/protocol/standards"


def verify(src, expected, *args, options=()):
    app = work / src.stem
    subprocess.run([cli, "build", "-O2", *options, src, app], check=True)
    for cmd in [[cli, "start", *options, src], [cli, "start-jit", *options, src], [app]]:
        assert subprocess.check_output([*cmd, *args]) == expected, cmd


with tempfile.TemporaryDirectory() as temp:
    work = Path(temp)
    websocket = standards.parents[1] / "edge/http/websocket"
    module = (websocket / "offer_fields.lsyn").read_bytes()
    verify(websocket / "offer_profile.lsyn", module)
    verify(websocket / "offer_check.lsyn", b"")
    verify(websocket / "registry_check.lsyn", b"")
    # Exercise the generated list independently of WebSocket uniqueness.
    (work / "offer_fields.lsyn").write_bytes(module)
    repeated = work / "repeat.lsyn"
    repeated.write_text(r"""import offer_fields
val fields = b"Host: x\r\nSec-WebSocket-Key: test\r\nSec-WebSocket-Version: 13"
var line = b"\r\nSec-WebSocket-Protocol: x"
for i in range(0, 9):
    line = line + line
val raw = fields + line
if case Some(result) = offer_fields.parse_fields(raw, 0, raw.byte_length()):
    assert result.field_sec_websocket_protocol.length() == 512
else:
    assert false
""")
    verify(repeated, b"", options=("--list-work-bytes", "131072"))
    client = standards.parents[1] / "edge/http/reference"
    range_module = (client / "range_fields.lsyn").read_bytes()
    verify(client / "range_profile.lsyn", range_module)
    (work / "range_fields.lsyn").write_bytes(range_module)
    response_module = (client / "response_fields.lsyn").read_bytes()
    verify(client / "response_profile.lsyn", response_module)
    (work / "response_fields.lsyn").write_bytes(response_module)
    verify(standards / "sdp_profile.lsyn", (standards / "sdp_line.lsyn").read_bytes())
    verify(standards / "sdp_check.lsyn", b"ok\n")
    verify(standards / "rtsp_profile.lsyn", (standards / "rtsp_fields.lsyn").read_bytes())
    verify(standards / "rtsp_check.lsyn",
           b"OPTIONS * RTSP/2.0\r\nCSeq: 1\r\n\r\n"
           b"OPTIONS rtsps://[::1]:322/a%2Fb?q RTSP/2.0\r\nUser-Agent: Test/1.0 \r\n"
           b"X-Note: a:b\r\ncSeQ:\t999999999 \r\n\r\n")

    driver = work / "driver.lsyn"
    driver.write_text(r'''from std.fieldgen import generate, Field, Rule, Part, Item, Component, generate_line, Line, Group, Occurs, generate_message
val a = Component("a", Item.Word)
val b = Component("b", Item.Decimal(1, 3))
val opt_c = Component("c", Item.Positive(9), true)
for sep in ["", " ", "\n", "é", "aa", "0"]:
    assert generate_line([Part.Joined(sep, [a, b])]).is_err()
assert generate_line([Part.Joined("/", [a])]).is_err()
assert generate_line([Part.Joined("/", [a, Component("A", Item.Word)])]).is_err()
assert generate_line([Part.Word("B"), Part.Joined("/", [a, b])]).is_err()
assert generate_line([Part.Joined("/", [opt_c, a])]).is_err()
assert generate_line([Part.Joined("/", [a, opt_c, b])]).is_err()
assert generate_line([Part.Joined("/", [a, Component("b", Item.OneOf(["a/b"]))])]).is_err()
assert generate_line([Part.Joined("/", [a, Component("b", Item.Charset("a/b"))])]).is_err()
assert generate_line([Part.Joined("/", [a, Component("b", Item.Positive(0))])]).is_err()
assert generate_line([Part.Joined("-/", [a, b])]).is_err()
assert generate_line([Part.Joined("-/", [a, b, Component("last", Item.Charset("a/b"))])]).is_err()
for bad in ["a b", "a,b", "a\n", "*", "a\"", "é"]:
    assert generate([Field("X", Rule.QuotedList(bad))]).is_err()
assert generate([Field("X", Rule.Value([]))]).is_err()
assert generate([Field("X", Rule.OptionalValue([Part.Word("a"), Part.Word("A")]))]).is_err()
val one = [Part.Word("text")]
val req = Line("key", "x=", one)
val opt = Line("opt", "x", one, Occurs.Optional)
val many = Line("many", "x=", one, Occurs.Repeat(1, 2))
assert generate_message([]).is_err()
val child = Line("child", "c=", one, Occurs.Optional)
val group = Group("many", [child])
assert generate_message([req], [group]).is_err()
assert generate_message([many], [group, Group("MANY", [req])]).is_err()
assert generate_message([many], [Group("many", [])]).is_err()
assert generate_message([many], [Group("many", [opt])]).is_err()
assert generate_message([many, child], [group]).is_err()
assert generate_message([many], [group, Group("many.child", [opt])]).is_err()
assert generate_message([many], [group, Group("many.child", [req])]).is_ok()
assert generate_message([req, Line("KEY", "y=", one)]).is_err()
assert generate_message([Line("key", "x\n", one)]).is_err()
assert generate_message([Line("key", "", one)]).is_err()
assert generate_message([Line("bad name", "x", one)]).is_err()
assert generate_message([Line("bad", "x", [])]).is_err()
assert generate_message([Line("bad", "x", one, Occurs.Repeat(1, 0))]).is_err()
assert generate_message([opt, req]).is_err()
assert generate_message([many, opt]).is_err()
assert generate_message([opt, Line("y", "y", one, Occurs.Repeat(0, 3)), req]).is_err()
assert generate_message([req, many]).is_ok()
assert generate_message([opt, Line("y", "y", one), req]).is_ok()
assert generate_line([]).is_err()
assert generate_line([Part.OneOf("x", [])]).is_err()
assert generate_line([Part.OneOf("x", ["a", "a"])]).is_err()
assert generate_line([Part.Repeat("x", Item.Word, 1, 2), Part.Word("z")]).is_err()
assert generate_line([Part.Repeat("x", Item.Word, 0, 0)]).is_err()
assert generate_line([Part.Repeat("x", Item.Word, 2, 1)]).is_err()
assert generate_line([Part.Repeat("x", Item.Decimal(0, 3), 0, 1)]).is_err()
assert generate_line([Part.Repeat("x", Item.OneOf([]), 0, 1)]).is_err()
assert generate_line([Part.OneOf("x", ["A"]), Part.Repeat("X", Item.Word, 0, 1)]).is_err()
for bad in ["", "a b", "a\n", "a\t", "é"]:
    assert generate_line([Part.Literal(bad)]).is_err()
    assert generate_line([Part.OneOf("x", ["ok", bad])]).is_err()
    assert generate_line([Part.Word(bad)]).is_err()
assert generate_line([Part.Word("a"), Part.Rest("A")]).is_err()
assert generate_line([Part.Rest("x"), Part.Literal("end")]).is_err()
assert generate_line([Part.Decimal("bad", 0, 3)]).is_err()
assert generate_line([Part.Decimal("bad", 4, 3)]).is_err()
assert generate_line([Part.Decimal("a", 1, 2), Part.Word("A")]).is_err()
assert generate([Field("Bad", Rule.Decimal(0, 1))]).is_err()
assert generate([Field("Bad", Rule.Decimal(3, 2))]).is_err()
val parts = [Part.Literal("HTTP/1.1"), Part.Decimal("status", 3, 3), Part.Rest("reason")]
assert generate([Field("X", Rule.Allow), Field("x", Rule.Reject)]).is_err()
for bad in ["", "A B", "a\n", "a:b", "a\"b", "é", "a_b"]:
    assert generate([Field(bad, Rule.Allow)]).is_err()
    assert generate([Field("x", Rule.HasToken(bad))]).is_err()
val rules = [Field("2-Id", Rule.Capture), Field("Type", Rule.Optional),
             Field("Accept", Rule.HasToken("yes")), Field("Must", Rule.RequiredOnce),
             Field("Once", Rule.Unique), Field("Extra", Rule.Allow), Field("Bad", Rule.Reject)]
console.write_line(generate(rules, reject_unknown = true, start_line = parts).value_or(""))?
''')
    for module, body in [("typed", subprocess.check_output([cli, "start", driver])),
                         ("open_block", None), ("closed_block", None)]:
        if body is None:
            flag = "true" if module == "closed_block" else "false"
            src = work / "empty.lsyn"
            parts = (r'[Part.Literal("a\\\"b"), Part.Repeat("opts", Item.OneOf(["A", "AB", "a"]), 0, 2)]'
                     if module == "closed_block" else '[Part.Repeat("args", Item.Word, 1, 2)]')
            src.write_text("from std.fieldgen import generate, Part, Item\n"
                           f"val parts = {parts}\n"
                           f'console.write_line(generate([], reject_unknown = {flag}, start_line = parts).value_or(""))?\n')
            body = subprocess.check_output([cli, "start", src])
        (work / (module + ".lsyn")).write_bytes(f"module {module}\nfrom std import fields\n".encode() + body)
    fixed = work / "fixed.lsyn"
    fixed.write_text('from std.fieldgen import Part, Item, generate_line\n'
                     'val parts = [Part.Repeat("pair", Item.Decimal(1, 2), 2, 2), Part.Word("unit")]\n'
                     'console.write_line(generate_line(parts).value_or(""))?\n')
    (work / "pair.lsyn").write_bytes(b"module pair\nfrom std import fields\n" +
                                    subprocess.check_output([cli, "start", fixed]))
    ordered = work / "ordered.lsyn"
    ordered.write_text('from std.fieldgen import Line, Part, Occurs, generate_message\n'
                       'val n = [Part.Decimal("number", 1, 2)]\n'
                       'val rows = [Line("nums", "n=", n, Occurs.Repeat(0, 2)), '
                       'Line("stop", "end=", n), Line("tail", "n=", n, Occurs.Optional)]\n'
                       'console.write_line(generate_message(rows).value_or(""))?\n')
    (work / "rows.lsyn").write_bytes(b"module rows\nfrom std import fields\n" +
                                    subprocess.check_output([cli, "start", ordered]))
    nested = work / "nested.lsyn"
    nested.write_text('from std.fieldgen import Line, Group, Part, Occurs, generate_message\n'
                      'val n = [Part.Decimal("value", 1, 2)]\n'
                      'val root = Line("book", "b=", n, Occurs.Repeat(1, 3))\n'
                      'val pages = Group("book", [Line("page", "p=", n, Occurs.Optional)])\n'
                      'val words = Group("book.page", [Line("word", "w=", n)])\n'
                      'console.write_line(generate_message([root], [words, pages]).value_or(""))?\n')
    (work / "books.lsyn").write_bytes(b"module books\nfrom std import fields\n" +
                                     subprocess.check_output([cli, "start", nested]))
    joined = work / "joined.lsyn"
    joined.write_text('from std.fieldgen import Part, Item, Component, generate_line\n'
                      'val fields = [Component("type", Item.OneOf(["A", "B"])), Component("id", Item.Decimal(2, 2)), '
                      'Component("key", Item.Charset("ab"), true), Component("count", Item.Positive(9), true)]\n'
                      'val parts = [Part.Joined(":", fields), Part.Word("unit")]\n'
                      'console.write_line(generate_line(parts).value_or(""))?\n')
    (work / "codes.lsyn").write_bytes(b"module codes\nfrom std import fields\n" +
                                     subprocess.check_output([cli, "start", joined]))
    opt = work / "opt.lsyn"
    opt.write_text('from std.fieldgen import Part, Item, Component, Rule, Field, generate\n'
                   'val pair = Part.Joined("/", [Component("name", Item.Word), Component("count", Item.Charset("123"))])\n'
                   'val rules = [Field("X", Rule.OptionalValue([pair])), Field("Y", Rule.Value([Part.Literal("ok")])), Field("Hint", Rule.Single), Field("Flag", Rule.Present), Field("Ids", Rule.QuotedList("V/")), Field("More", Rule.QuotedList(""))]\n'
                   'console.write_line(generate(rules).value_or(""))?\n')
    (work / "optional_fields.lsyn").write_bytes(b"module optional_fields\nfrom std import fields\n" +
                                               subprocess.check_output([cli, "start", opt]))
    check = work / "check.lsyn"
    check.write_text(r'''import typed
import open_block
import pair
import rows
import books
import codes
import range_fields
import optional_fields
import response_fields
import closed_block
from std import fields
assert pair.parse_line(b"1 22 kg\r\n", 0, 9) == Some(pair.StartLine(9, [1, 22], fields.Span(5, 7)))
for wrong in [b"1 kg\r\n", b"1 2 3 kg\r\n", b"1 2\r\n", b"1 222 kg\r\n"]:
    assert pair.parse_line(wrong, 0, wrong.byte_length()).is_none()
assert closed_block.parse_line(b"a\\\"b\r\n", 0, 6).is_some()
assert rows.parse_message(b"end=1\r\n", 0, 7) == Some(rows.Message([], rows.Line_stop(7, 1), None))
val block = b"n=1\r\nn=2\r\nend=3\r\nn=4\r\n"
assert rows.parse_message(block, 0, block.byte_length()) == Some(rows.Message([rows.Line_nums(5, 1), rows.Line_nums(10, 2)], rows.Line_stop(17, 3), Some(rows.Line_tail(22, 4))))
for wrong in [b"end=1\r\nn=x\r\n", b"n=1\r\n" + block, b"n=1\r\n", b"end=1\r\nend=2\r\n"]:
    assert rows.parse_message(wrong, 0, wrong.byte_length()).is_none()
val library = b"b=1\r\np=2\r\nw=3\r\nb=4\r\n"
if case Ok(result) = books.read_message(library, 0, library.byte_length()):
    assert result.field_book[0].head.field_value == 1
    assert result.field_book[0].next == 15
    assert result.field_book[1].field_page.is_none()
    if case Some(page) = result.field_book[0].field_page:
        assert page.field_word.field_value == 3
    else:
        assert false
else:
    assert false
assert books.read_message(library, 0, 10) == Err(books.MessageError(10, "book.page.word"))
assert codes.parse_line(b"A:09 x\r\n", 0, 8) == Some(codes.StartLine(8, fields.Span(0, 1), 9, None, None, fields.Span(5, 6)))
assert codes.parse_line(b"B:10:ab x\r\n", 0, 11) == Some(codes.StartLine(11, fields.Span(0, 1), 10, Some(fields.Span(5, 7)), None, fields.Span(8, 9)))
val code = b"xxB:10:a:9 x\r\nmore"
assert codes.parse_line(code, 2, 14) == Some(codes.StartLine(14, fields.Span(2, 3), 10, Some(fields.Span(7, 8)), Some(9), fields.Span(11, 12)))
for n in range(2 as UInt[64], 14 as UInt[64]):
    assert codes.parse_line(code, 2, n).is_none()
for bad in [b"A", b"A:1", b"A:10:", b"A:10:b:", b"A:10::2", b"A:10:c", b"A:10:b:0", b"B:10:b:10", b"A:10:b:1:2", b"C:10"]:
    val line = bad + b" x\r\n"
    assert codes.parse_line(line, 0, line.byte_length()).is_none()
val ranged = b"xx\tbytes 00-09/10 \tzz"
val parsed = range_fields.Value_content_range(fields.Span(3, 17), fields.Span(3, 8), 0, 9, 10)
assert range_fields.parse_value_content_range(ranged, 2, 19) == Some(parsed)
assert range_fields.parse_value_content_range(ranged, 2, 17) == Some(parsed)
assert range_fields.parse_value_content_range(ranged, 2, 20).is_none()
assert range_fields.parse_value_content_range(ranged, 2, 1).is_none()
assert range_fields.parse_value_content_range(ranged, 2, 22).is_none()
for tail in [b"0/9-10", b"0-9-10", b"0/9/10", b"-9/10", b"0-/10", b"0-9/", b"0-9/*", b"0-9/10/2", b"0 -9/10", b"0-9/10\r\n", b"0-9/18446744073709551616"]:
    val bad = b"bytes " + tail
    assert range_fields.parse_value_content_range(bad, 0, bad.byte_length()).is_none()
val only = b"Y: ok"
assert optional_fields.parse_fields(only, 0, 5) == Some(optional_fields.Fields(None, optional_fields.Value_y(fields.Span(3, 5)), None, false, None, None))
# Test the whole ASCII alphabet, every high byte, and both bounded paths.
for code in range(0 as UInt[64], 256):
    val octet = code.to_be_bytes()[7:]
    val content = b"\"abcdefghijklmnop" + octet + b"xyz\""
    for suffix in [b"", b"\r\n", b"after"]:
        val empty: Option[fields.QuotedList] = None
        val incoming = fields.collect_quoted(take empty, content + suffix, 0, content.byte_length(), b"W/")
        if case Some(parsed) = incoming:
            assert parsed.valid == (code >= 33 and code <= 126 and code != 34)
        else:
            assert false
# Bytes following the window still belong to the same alphabet.
assert fields.bounds(b"[Name: abcdef]", 1, 10) == Some((5 as UInt[64], 10 as UInt[64]))
assert fields.bounds(b"[Name: abcdef]", 1, 5) == None
assert fields.word_end(b"[abcdef]", 1, 4) == Some(4 as UInt[64])
assert fields.matches(b"[abcdef]", 1, 4, b"abcd")
assert fields.delimiter(b"[ab:c,]", 1, 3, b",:") == 3
assert fields.delimiter(b"[ab:c,]", 1, 6, b",:") == 3
assert fields.contains_token(b"[X, Close   Y]", 1, 10, b"close")
assert not fields.contains_token(b"[X, Close   Y]", 1, 8, b"close")
var sequence: Option[fields.QuotedList] = None
sequence = fields.collect_quoted(take sequence, b"\"a\"", 0, 3, b"W/")
val snapshot = sequence
sequence = fields.collect_quoted(take sequence, b"W/\"b\"", 0, 5, b"W/")
assert snapshot.value_or(fields.QuotedList()).items == [fields.QuotedItem(b"\"a\"", false)]
assert sequence.value_or(fields.QuotedList()).items.length() == 2
fields.read_quoted(inout sequence, b"\"bad\"", 0, 4, b"W/")
assert not sequence.value_or(fields.QuotedList()).valid
assert snapshot.value_or(fields.QuotedList()).valid
val quoted = b"??Y: ok\r\nIds: ,V/\"a,b\", \r\nIDS: \"\"\r\nMore: *??"
if case Some(result) = optional_fields.parse_fields(quoted, 2, quoted.byte_length() - 2):
    assert result.field_ids.is_some() and result.field_more.is_some()
    val ids = result.field_ids.value_or(fields.QuotedList())
    val more = result.field_more.value_or(fields.QuotedList())
    assert ids.valid and not ids.wildcard
    assert ids.items == [fields.QuotedItem(b"\"a,b\"", true), fields.QuotedItem(b"\"\"", false)]
    assert not ids.matches(b"\"a,b\"")
    assert ids.matches(b"\"a,b\"", allow_prefixed = true)
    assert ids.matches(b"\"\"") and not ids.matches(b"")
    assert more.matches(b"") and more.valid and more.wildcard
else:
    assert false
for bad in [b"V/\"x\"", b"*,", b"*\r\nMore: *", b"\"ok\"\r\nMore: bad\r\nMore: \"ok\"", b"\"bad\"\"bad\""]:
    val raw_list = b"Y: ok\r\nMore: " + bad
    if case Some(result) = optional_fields.parse_fields(raw_list, 0, raw_list.byte_length()):
        val invalid = result.field_more.value_or(fields.QuotedList())
        assert not invalid.valid and not invalid.matches(b"\"ok\"", allow_prefixed = true)
    else:
        assert false
val hints = b"Y: ok\r\nHint: abc\r\nFlag:\r\nflag: false"
if case Some(result) = optional_fields.parse_fields(hints, 0, hints.byte_length()):
    assert result.field_hint == Some(fields.Span(12, 16)) and result.field_flag
else:
    assert false
for extra in [b"\r\nhInT: x", b"\r\nHint: x\r\nHint: y"]:
    val repeated = hints + extra
    if case Some(result) = optional_fields.parse_fields(repeated, 0, repeated.byte_length()):
        assert result.field_hint.is_none() and result.field_flag
    else:
        assert false
val both = b"Y: ok\r\nX: a/1231"
if case Some(result) = optional_fields.parse_fields(both, 0, 15):
    assert result.field_x == Some(optional_fields.Value_x(fields.Span(10, 15), fields.Span(10, 11), fields.Span(12, 15)))
else:
    assert false
for extra in [b"X:a/1\r\nx:a/1", b"X: a/0", b"X:", b"X:a/1 b", b"X:a/\t1", b"X: a/1\r\nY:ok"]:
    val bad = only + b"\r\n" + extra
    assert optional_fields.parse_fields(bad, 0, bad.byte_length()).is_none()
val options = b"xxa\\\"b AB a\r\nnext"
assert closed_block.parse_line(options, 2, options.byte_length()) == Some(closed_block.StartLine(13, [fields.Span(7, 9), fields.Span(10, 11)]))
for tail in [b" ", b" AB ", b" A  B", b" A A A", b" ABC", b" aB", b"\tA", b" B"]:
    val bad = b"a\\\"b" + tail + b"\r\n"
    assert closed_block.parse_line(bad, 0, bad.byte_length()).is_none()
assert open_block.parse_line(b"go x\r\n", 0, 6) == Some(open_block.StartLine(6, [fields.Span(0, 2), fields.Span(3, 4)]))
for invalid in [b"\r\n", b" x\r\n", b"x \r\n", b"x  y\r\n", b"x y z\r\n", b"x\ty\r\n", b"x\n"]:
    assert open_block.parse_line(invalid, 0, invalid.byte_length()).is_none()
val response = b"xxHTTP/1.1 200 All good\r\nAfter: yes"
assert typed.parse_line(response, 2, response.byte_length()) == Some(typed.StartLine(25, 200, fields.Span(15, 23)))
for i in range(2 as UInt[64], 25 as UInt[64]):
    assert typed.parse_line(response, 2, i).is_none()
assert typed.parse_line(response, 2, 1).is_none()
assert typed.parse_line(response, 2, response.byte_length() + 1).is_none()
assert typed.parse_line(b"HTTP/1.1 200 \r\n", 0, 15) == Some(typed.StartLine(15, 200, fields.Span(13, 13)))
for tail in [b"20 OK\r\n", b"0200 OK\r\n", b"+20 OK\r\n", b"2a0 OK\r\n", b"200 OK\n", b"200\r\n", b" 200 OK\r\n", b"200 A\tB\r\n", b"200 \xff\r\n"]:
    val invalid = b"HTTP/1.1 " + tail
    assert typed.parse_line(invalid, 0, invalid.byte_length()).is_none()
assert fields.decimal(b"x \t0008 \ty", 1, 9, 1, 4, true) == Some(8)
assert fields.decimal(b"0008", 0, 4, 1, 3).is_none()
assert fields.decimal(b" 8", 0, 2, 1, 2).is_none()
assert fields.decimal(b"0", 0, 1, 1, 1) == Some(0)
assert fields.decimal(b"0", 0, 2, 1, 1).is_none()
assert fields.decimal(b"0", 1, 0, 1, 1).is_none()
assert fields.decimal(b"18446744073709551615", 0, 20, 1, 20) == Some(18446744073709551615 as UInt[64])
for bad in [b"", b"\t ", b"1 0", b"1\t0", b"+8", b"-8", b"8,8", b"8\x00", b"18446744073709551616", b"999999999999999999999"]:
    assert fields.decimal(bad, 0, bad.byte_length(), 1, 30, true).is_none()
val padded = b"!!Content-Length:\t000000000000000000000000008 \t??"
assert response_fields.parse_fields(padded, 2, padded.byte_length() - 2) == Some(response_fields.Fields(8))
for block in [b"Other: 8", b"Content-Length:", b"Content-Length: +8\r\nContent-Length: 8", b"Content-Length: 8\r\ncontent-length: 8", b"Content-Length: 18446744073709551616"]:
    assert response_fields.parse_fields(block, 0, block.byte_length()).is_none()
val message = b"2-Id: a\r\nMust:"
val n = message.byte_length()
assert typed.parse_fields(b"x" + message + b"suffix", 1, n + 1) == Some(typed.Fields(fields.Span(6, 8), None, false))
assert typed.parse_fields(message, 1, 0).is_none()
assert typed.parse_fields(message, 0, n + 1).is_none()
assert typed.parse_fields(b"2-Id: a", 0, 7).is_none()
val good = message + b"\r\nType:b\r\nAccept: no\r\nAccept: yEs , no\r\nExtra:1\r\nExtra:2"
assert typed.parse_fields(good, 0, good.byte_length()) == Some(typed.Fields(fields.Span(5, 7), Some(fields.Span(n + 7, n + 8)), true))
for extra in [b"Other: 2", b"Bad: 1", b"Must: 1", b"Once: 1\r\noNCe: 2", b"2-Id: b", b"Type:b\r\nType:a", b""]:
    val raw = message + b"\r\n" + extra
    assert typed.parse_fields(raw, 0, raw.byte_length()).is_none()
assert open_block.parse_fields(message, 0, n).is_some()
assert open_block.parse_fields(b"x: \n", 0, 4).is_none()
assert closed_block.parse_fields(message, 0, n).is_none()
assert closed_block.parse_fields(b"", 0, 0).is_some()
console.write_line("ok")?
''')
    verify(check, b"ok\n")
