"""Borrowed Bytes windows keep the original owner and use relative offsets."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, error=None):
    p = subprocess.run(args, capture_output=True, text=True)
    output = p.stdout + p.stderr
    if error:
        assert p.returncode and error in output, (args, output)
    else:
        assert not p.returncode, (args, output)
    return output


with tempfile.TemporaryDirectory() as directory:
    src = Path(directory) / "main.lsyn"
    app = Path(directory) / "app"
    src.write_text("""from std import fields

function read(borrow bytes: Bytes[:], offset: UInt[64]) -> UInt[8]:
    requires offset < bytes.byte_length()
    ensures result == bytes[offset]
    assert bytes.get(bytes.length()) == None
    return bytes[offset]

function change(inout raw: Bytes) -> UInt[64]:
    raw = b"?"
    return 1

var original = b":abc/"
val snapshot = borrow original[1:4]
assert read(snapshot, change(inout original)) == 98
assert read(snapshot, 2) == 99
assert original == b"?"

function forward(borrow first: Bytes[:], borrow second: Bytes[:]) -> UInt[8]:
    assert first[0] == 65
    assert second[0] == 66
    return read(second, 1)

function check_ranges(borrow raw: Bytes) -> UInt[8]:
    val left = borrow raw[1:2]
    val right = borrow raw[2:4]
    return forward(second = right, first = left)

assert check_ranges(b"!ABC?") == 67

function number(borrow raw: Bytes) -> Option[UInt[64]]:
    val digits = borrow raw[1:raw.byte_length() - 1]
    return fields.decimal_digits(digits)

assert number(b":/") == None
assert number(b":+1/") == None
assert number(b":18446744073709551615/") == Some(18446744073709551615)
assert number(b":18446744073709551616/") == None

function port(borrow raw: Bytes) -> Option[UInt[64]]:
    return fields.decimal(raw, 1, 6, 1, 5)

function inspect(borrow raw: Bytes, start: UInt[64], stop: UInt[64]) -> UInt[8]:
    val part = borrow raw[start:stop]
    assert part.byte_length() == 3
    assert part[0] == 65
    assert part.get(2) == Some(67)
    assert part.get(3) == None
    assert part.get(-1) == None
    var i: UInt[64] = 0
    for byte in part:
        assert byte == part[i]
        i += 1
    assert i == 3
    for (position, byte) in enumerate(part):
        assert byte == part[position]
        i += 1
    assert i == 6
    return part[1]

assert inspect(b"01ABC34", 2, 5) == 66
assert port(b":00080/") == Some(80)
assert fields.decimal(b"9 \t00080 \t7", 1, 10, 1, 5, true) == Some(80)
assert fields.decimal(b"9\t 7", 1, 3, 1, 5, true) == None
assert fields.decimal(b"9 01 2 7", 1, 7, 1, 5, true) == None
""")
    for name in ("inspect", "port", "check_ranges", "number"):
        run(cli, "check", "--no-blob-copy", name, src)
    for mode in ("start", "start-jit"):
        assert "Bytes slice" not in run(cli, mode, "--data-cost", src)
    run(cli, "build", "--data-cost", src, app)
    assert "Bytes slice" not in run(app)

    src.write_text("""function materialize(borrow part: Bytes[:]) -> Bytes:
    return part.to_bytes()

function own(raw: Bytes) -> Bytes:
    val part = borrow raw[1:2]
    return materialize(part)

assert own(b"abc") == b"b"
var raw = b"abc"
val mid = borrow raw[1:2]
raw = b"x"
assert mid[0] == 98
assert mid.to_bytes() == b"b"
assert raw[0] == 120
val all = borrow raw[:]
assert all[0] == 120
val suffix = borrow raw[1:]
assert suffix.is_empty()
val prefix = borrow raw[:0]
assert prefix.get(0) == None
""")
    run(cli, "check", "--no-blob-copy", "own", src, error="E_BLOB_COPY")
    for mode in ("start", "start-jit"):
        report = run(cli, mode, "--data-cost", src)
        assert report.count("Bytes slice (output) | 1 bytes") == 2, report
    run(cli, "build", src, app)
    run(app)

    for line in ("return part", "val leak = [part]", "val leak = part[:]",
                 "val f: () -> UInt[8] effects [] = () => part[0]",
                 "ignore size(part)", "ignore part.to_list()", "var leak = part"):
        src.write_text("""function size(borrow raw: Bytes) -> UInt[64]:
    return raw.byte_length()

function leak(raw: Bytes) -> Bytes:
    val part = borrow raw[1:2]
    """ + line + ("" if line.startswith("return") else "\n    return raw") + "\n")
        run(cli, "check", src, error="E_ACCESS")

        src.write_text(src.read_text().replace("leak(raw: Bytes) -> Bytes:\n    val part = borrow raw[1:2]",
                                               "leak(borrow part: Bytes[:]) -> Bytes:"))
        run(cli, "check", src, error="E_ACCESS")

    for parameter in ("part: Bytes[:]", "take part: Bytes[:]", "inout part: Bytes[:]",
                      'borrow part: Bytes[:] = b""'):
        src.write_text(f"function size({parameter}) -> UInt[64]:\n    return part.byte_length()\n")
        run(cli, "check", src, error="E_ACCESS")

    for line in ("ignore size(raw)", "ignore size((raw, 0, 3))", "val f = size"):
        src.write_text("""function size(borrow part: Bytes[:]) -> UInt[64]:
    return part.byte_length()

val raw = b"abc"
""" + line + "\n")
        run(cli, "check", src, error="E_ACCESS")

    for line in ("var part = borrow raw[:]", "val part = borrow raw[::2]", "val part = borrow raw"):
        src.write_text('val raw = b"abc"\n' + line + "\n")
        run(cli, "check", src, error="E_ACCESS")

    for bounds, error in (("2:1", "begins after"), ("1:4", "exceeds source"),
                          ("1:18446744073709551615", "exceeds source"), ("1:2", "index 1, length 1")):
        src.write_text(f'val part = borrow b"abc"[{bounds}]\nassert part[1] == 99\n')
        for mode in ("start", "start-jit"):
            run(cli, mode, src, error=error)
    run(cli, "build", src, app)
    run(app, error="index 1, length 1")

    src.write_text("""function outside(borrow part: Bytes[:]) -> UInt[8]:
    return part[1]

val part = borrow b"abc"[1:2]
assert outside(part) == 99
""")
    for mode in ("start", "start-jit"):
        run(cli, mode, src, error="index 1, length 1")
    run(cli, "build", src, app)
    run(app, error="index 1, length 1")

    # The direct task-call fast path must not bypass closure capture checks.
    src.write_text("""function size(borrow part: Bytes[:]) -> UInt[64]:
    return part.length()

function pair(borrow part: Bytes[:]) -> (UInt[64], UInt[64]):
    effects [suspend]
    val (first, second) = with val group = tasks.scope():
        val x = group.spawn(() => size(part))
        val y = group.spawn(() => size(part))
        (group.join(x), group.join(y))
    return (first, second)
""")
    run(cli, "check", src, error="E_ACCESS")

    # Repeated forwarding must not retain an additional owner per frame.
    chain = """function level0(borrow part: Bytes[:]) -> UInt[8]:
    return part[0]

"""
    for i in range(1, 6):
        chain += f"""function level{i}(borrow part: Bytes[:]) -> UInt[8]:
    return level{i-1}(part)

"""
    src.write_text(chain + """val raw = b"abcde"
val part = borrow raw[1:3]
assert level5(part) == 98
""")
    run(cli, "check", "--no-blob-copy", "level5", src)
    for mode in ("start", "start-jit"):
        assert "Text/Bytes 5," in run(cli, mode, "--data-cost", src)
    run(cli, "build", "--data-cost", src, app)
    assert "Text/Bytes 5," in run(app)

    # A default helper borrows a range, and named arguments reorder two
    # windows around inout and take operands in the same call.
    src.write_text("""function chosen(borrow digits: Bytes[:], offset: UInt[64] = digits.length() - 1) -> UInt[8]:
    return digits[offset]

function bump(borrow left: Bytes[:], inout total: UInt[64], borrow right: Bytes[:], take extra: Bytes) -> UInt[8]:
    total += left.length() + right.length() + extra.byte_length()
    return chosen(right)

var raw = b"#ABCD!"
val a = borrow raw[1:2]
val b = borrow raw[2:5]
var n: UInt[64] = 0
val suffix = b"!!"
assert bump(right = b, left = a, total = inout n, extra = take suffix) == 68
assert n == 6
""")
    for mode in ("start", "start-jit"):
        run(cli, mode, "--blob-live-bytes", "8", src)
    run(cli, "build", "--blob-live-bytes", "8", src, app)
    run(app)

    # Charge the request once and account for decoding and normalizing the host.
    syntax = Path(__file__).resolve().parents[2] / "examples/edge/src/http1_syntax.lsyn"
    (src.parent / syntax.name).write_bytes(syntax.read_bytes())
    request = "GET / HTTP/1.1\r\nHost: example.test:00080\r\nX-Pad: " + "x" * 8192 + "\r\n\r\n"
    start = request.index("example.test")
    stop = request.index("\r", start)
    src.write_text(f"""from http1_syntax import authority
val raw = b{json.dumps(request)}
assert authority(raw, {start}, {stop}) == Some("example.test")
""")
    limit = len(request) + 24
    for mode in ("start", "start-jit"):
        report = run(cli, mode, "--data-cost", "--blob-live-bytes", str(limit), src)
        assert f"Text/Bytes {limit}," in report, report
        assert "Text decode (output) | 12 bytes" in report and "Bytes slice" not in report, report
        run(cli, mode, "--blob-live-bytes", str(limit - 1), src, error="E_LIMIT")
    run(cli, "build", "--data-cost", "--blob-live-bytes", str(limit), src, app)
    assert f"Text/Bytes {limit}," in run(app)
    run(cli, "build", "--blob-live-bytes", str(limit - 1), src, app)
    run(app, error="E_LIMIT")

    # All 126 inclusive/exclusive boundary combinations on five distinct bytes.
    src.write_text("""function inspect(borrow parent: Bytes[:], start: UInt[64], stop: UInt[64]):
    val child = borrow parent[start:stop]
    val all = borrow child[:]
    assert all.length() == stop - start
    assert all.get(all.length()) == None
    val tail = borrow all[all.length():]
    assert tail.is_empty()
    val prefix = borrow parent[:stop]
    val suffix = borrow prefix[start:]
    var count: UInt[64] = 0
    for byte in suffix:
        assert byte == all[count]
        assert byte == parent[start + count]
        count += 1
    assert count == child.byte_length()

function test_windows(borrow raw: Bytes):
    val size = raw.byte_length()
    for left in range(0, size + 1):
        for right in range(left, size + 1):
            val parent = borrow raw[left:right]
            for i in range(0, parent.length()):
                assert parent[i] == raw[left + i]
            for first in range(0, parent.length() + 1):
                for stop in range(first, parent.length() + 1):
                    inspect(parent, first, stop)

test_windows(b"ABCDE")
""")
    run(cli, "check", "--no-blob-copy", "test_windows", src)
    options = ("--data-cost", "--blob-live-bytes", "5")
    for mode in ("start", "start-jit"):
        assert "Text/Bytes 5," in run(cli, mode, *options, src)
    run(cli, "build", *options, src, app)
    assert "Text/Bytes 5," in run(app)

    # The child retains the original backing even after rebinding. The two
    # effects must occur exactly once, left to right.
    src.write_text("""function next(inout n: UInt[64]) -> UInt[64]:
    n += 1
    return n

var n: UInt[64] = 0
var raw = b"!!ABC?"
val parent = borrow raw[2:5]
val child = borrow parent[next(inout n):next(inout n)]
raw = b""
assert n == 2
assert child.to_bytes() == b"B"
assert parent[0] == 65
""")
    for mode in ("start", "start-jit"):
        report = run(cli, mode, "--data-cost", src)
        assert report.count("Bytes slice (output) | 1 bytes") == 1, report
    run(cli, "build", src, app)
    run(app)

    # A relative upper bound can fit the backing while exceeding the
    # parent. Validate even an unused child, before adding the base offset.
    for bounds, error in (("2:1", "begins after"), ("3:", "begins after"),
                          ("18446744073709551615:18446744073709551615", "exceeds parent"),
                          (":3", "exceeds parent")):
        src.write_text(f"""function invalid(borrow parent: Bytes[:]):
    val child = borrow parent[{bounds}]

val parent = borrow b"abcdef"[2:4]
invalid(parent)
""")
        for mode in ("start", "start-jit"):
            run(cli, mode, src, error=error)
    run(cli, "build", src, app)
    run(app, error="exceeds parent")

    for line in ("return child", "val leak = [child]", "val f: () -> UInt[8] effects [] = () => child[0]"):
        src.write_text("""function leak(borrow parent: Bytes[:]) -> Bytes:
    val child = borrow parent[1:]
    """ + line + ("" if line.startswith("return") else '\n    return b""') + "\n")
        run(cli, "check", src, error="E_ACCESS")

    # Errors are byte offsets relative to the window. Neither truncated
    # characters nor invalid bytes outside it can change that interpretation.
    src.write_text(r"""function decode(borrow raw: Bytes, first: UInt[64], stop: UInt[64]) -> Result[Text, EncodingError]:
    val parent = borrow raw[:stop]
    val window = borrow parent[first:]
    return window.decode_utf8()

val raw = b"\xffA\xc3\xa9\xf0\x9f\x98\x80\xff"
assert decode(raw, 1, 8) == Ok("Aé😀")
assert decode(raw, 1, 7) == Err(EncodingError.InvalidUtf8(3))
assert decode(raw, 3, 8) == Err(EncodingError.InvalidUtf8(0))
assert decode(raw, 1, 9) == Err(EncodingError.InvalidUtf8(7))
assert decode(raw, 9, 9) == Ok("")
assert decode(raw, 0, 9) == Err(EncodingError.InvalidUtf8(0))
""")
    assert "UTF-8 decode" in run(cli, "check", "--data-cost", src)
    run(cli, "check", "--no-blob-copy", "decode", src, error="E_BLOB_COPY")
    run(cli, "build", "--data-cost", src, app)
    for output in (run(cli, "start", "--data-cost", src),
                   run(cli, "start-jit", "--data-cost", src), run(app)):
        assert "Text decode (output) | 7 bytes | calls 2" in output and "Bytes slice" not in output, output

    # Bad input returns Err even when the input exhausts the live budget.
    src.write_text(r"""val raw = b"<a\xffb>"
val field = borrow raw[1:4]
assert field.decode_utf8() == Err(EncodingError.InvalidUtf8(1))
""")
    options = ("--data-cost", "--blob-live-bytes", "5")
    run(cli, "build", *options, src, app)
    for output in (run(cli, "start", *options, src), run(cli, "start-jit", *options, src), run(app)):
        assert "Text/Bytes 5," in output and "Text decode" not in output, output

    # A full valid window can share storage, but the result still has a
    # logical charge. A resource failure must never become InvalidUtf8.
    src.write_text("""val raw = b"abc"
val field = borrow raw[:]
assert field.decode_utf8() == Ok("abc")
""")
    run(cli, "build", "--data-cost", src, app)
    for output in (run(cli, "start-jit", "--data-cost", src), run(app)):
        assert "copied 0 bytes | shared 3 bytes" in output, output
    for mode in ("start", "start-jit"):
        run(cli, mode, "--blob-live-bytes", "5", src, error="E_LIMIT")
    run(cli, "build", "--blob-live-bytes", "5", src, app)
    run(app, error="E_LIMIT")

    # Literal and runtime sets share relative offsets, even for inverted
    # and oversized limits. Bounds may have side effects.
    src.write_text("""function step(inout calls: UInt[64]) -> UInt[64]:
    calls += 1
    return calls

function scan(borrow input: Bytes[:], borrow alphabet: Bytes):
    assert input.skip_any(b"ab") == 3
    assert input.skip_any(alphabet, 0) == 3
    assert input.skip_any(b"ab", 0, 2) == 2
    assert input.skip_any(b"ab", 3, 1) == 1
    assert input.skip_any(alphabet, 3, 1) == 1
    assert input.skip_any(b"ab", 18446744073709551615) == 4
    assert input.skip_any(alphabet, 18446744073709551615, 18446744073709551615) == 4
    assert input.skip_any(b"ab!", 0, 18446744073709551615) == 4
    assert input.skip_any(b"", 1) == 1
    var calls: UInt[64] = 0
    assert input.skip_any(b"ab", step(inout calls), step(inout calls)) == 2
    assert calls == 2

val parent = borrow b"!aaab!a?"[1:7]
val child = borrow parent[1:5]
scan(child, b"ab")
val empty = borrow child[4:]
assert empty.skip_any(b"ab!") == 0
""")
    run(cli, "check", "--no-blob-copy", "scan", src)
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, app)
    run(app)

    # Exercise the generated parser with a query longer than the path.
    parser = syntax.with_name("http1_request.lsyn")
    (src.parent / parser.name).write_bytes(parser.read_bytes())
    for prefix in ("", "http://example.test:00080"):
        request = "GET " + prefix + "/a%2Fb?x=" + "x" * 4096 + " HTTP/1.1\r\nHost: example.test:00080"
        src.write_text(f"""from http1_request import parse_head
val request = b{json.dumps(request)}
assert parse_head(request, 0, request.byte_length()) == Some(("GET", "example.test", "/a%2Fb", false))
""")
        options = ("--data-cost", "--blob-live-bytes", str(len(request) + 128))
        run(cli, "build", *options, src, app)
        for output in (run(cli, "start", *options, src), run(cli, "start-jit", *options, src), run(app)):
            assert "Bytes slice" not in output and "Text decode (output) | 6 bytes" in output, output
            if "measured Text/Bytes" in output:
                assert "copied 21 bytes" in output, output

    # Compare bounded searches with an isolated buffer, including empty
    # patterns, invalid start/stop pairs and overlapping reverse matches.
    src.write_text(r"""function probe(borrow view: Bytes[:], borrow needle: Bytes) -> Option[UInt[64]]:
    return view.find(needle)

function compare(borrow view: Bytes[:], borrow raw: Bytes):
    for needle in [b"", b"a", b"b", b"ab", b"aba", b"aba!", b"!a", b"\x00\xff", b"anything long"]:
        assert probe(view, needle) == raw.find(needle)
        assert view.rfind(needle) == raw.rfind(needle)
        assert view.find_any(needle) == raw.find_any(needle)
        for start in range(0, raw.byte_length() + 2):
            assert view.find(needle, start) == raw.find(needle, start)
            assert view.rfind(needle, start) == raw.rfind(needle, start)
            assert view.find_any(needle, start) == raw.find_any(needle, start)
            for stop in range(0, raw.byte_length() + 2):
                assert view.find(needle, start, stop) == raw.find(needle, start, stop)
                assert view.rfind(needle, start, stop) == raw.rfind(needle, start, stop)
                assert view.find_any(needle, start, stop) == raw.find_any(needle, start, stop)

val parent = borrow b"!xababa!?"[1:8]
val child = borrow parent[1:6]
compare(child, b"ababa")
assert child.find(b"aba") == Some(0)
assert child.rfind(b"aba") == Some(2)
assert child.rfind(b"aba", 4) == Some(0)
assert child.find_any(b"!?") == None
assert child.find_any(b"x!") == None
assert child.find(b"aba!") == None
assert child.find(b"a", 18446744073709551615) == None
assert child.find_any(b"ab", 0, 18446744073709551615) == None
assert child.rfind(b"", 18446744073709551615) == None
val empty = borrow child[3:3]
compare(empty, b"")

function step(inout n: UInt[64]) -> UInt[64]:
    n += 1
    return n

var n: UInt[64] = 0
assert child.find(b"b", step(inout n), step(inout n)) == Some(1)
assert n == 2
assert child.find(b"", 5, 5) == Some(5)
assert child.find_any(b"ab", 4, 3) == None
assert child.rfind(b"aba", 1, 5) == Some(2)
val binary = borrow b"!\x00\xff!"[1:3]
compare(binary, b"\x00\xff")
""")
    run(cli, "check", "--no-blob-copy", "probe", src)
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", "-O2", src, app)
    run(app)
