"""Opt-in range postcondition elimination must follow the exact verified MIR."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
flag = "--elide-proven"
source = """from std import iter

function repeat_prefix(data: Array[UInt[8], 12], period: UInt[64]) -> Array[UInt[8], 12]:
    requires 0 < period and period <= data.length()
    ensures iter.all(range(data.length()), i => result[i] == data[i % period])
    var out = data
    for i in range(data.length() - period):
        out[period + i] = out[i]
    return out

@entry
function main():
    var data: Array[UInt[8], 12] = Array(1,2,3,4,5,6,7,8,9,10,11,12)
    var out = repeat_prefix(data, 5)
    assert out[11] == 2
"""
expensive = """from std import iter

function size(n: Int) -> Int:
    requires n >= 0
    ensures iter.all(range(n), i => 0 <= i and i < result)
    return n

@entry
function main():
    assert size(10000) == 10000
"""


def run(*args, error=None):
    p = subprocess.run(args, capture_output=True, text=True, timeout=30)
    if error:
        assert p.returncode == 1 and f"error[{error}]" in p.stderr, p
    else:
        assert p.returncode == 0 and not p.stderr, p
    return p.stdout


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "main.lsyn"
    app = Path(work) / "app"

    def build(code, count, *options):
        src.write_text(code)
        output = run(cli, "build", *options, flag, src, app)
        assert output.strip() == f"Proven range postconditions removed: {count}", output
        assert src.read_text() == code

    assert flag in run(cli, "--help", "build")
    run(cli, "build", flag, flag, src, app, error="E_ARGUMENT")
    for level in ("-O0", "-O2"):
        # A step budget distinguishes actual elimination from dropping
        # only the final Ensure instruction after evaluating its argument.
        src.write_text(expensive)
        assert not run(cli, "build", level, "--steps", "1000", src, app)
        run(app, error="E_LIMIT")
        build(expensive, 1, level, "--steps", "1000")
        run(app)

    # A list copied from a nonzero offset must retain its source position.
    # An unproved postcondition must still run in the optimized binary.
    window = """from std import iter

function window(borrow data: List[Int], start: UInt[64]) -> List[Int]:
    requires start <= data.length()
    ensures iter.all(range(result.length()), i => result[i] == data[start + i])
    var out: List[Int] = []
    for i in range(start, data.length()):
        out.append(data[i])
    return out

@entry
function main():
    assert window([1, 2, 3], 1) == [2, 3]
"""
    build(window, 1, "-O2")
    run(app)
    build(window.replace("data[start + i]", "data[i]"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    even = expensive.replace("range(n)", "range(0, n, 2)")
    build(even, 1, "--steps", "1000")
    run(app)
    build(even.replace("0 <= i and i < result", "i % 2 == 0"), 1, "--steps", "1000")
    run(app)
    build(even.replace("0, n, 2", "0, n, 0"), 0)
    run(app, error="E_ASSERT")
    build(even.replace("0, n, 2", "0, n, n").replace("n >= 0", "n > 0"), 0)
    run(app)
    search = even.replace("iter.all", "iter.any").replace("0 <= i and i < result", "i == 9000")
    search = search.replace("n >= 0", "n > 9000")
    build(search, 1, "--steps", "1000")
    run(app)
    build(search.replace("i == 9000", "i == 9001"), 0)
    run(app, error="E_POSTCONDITION")
    build(expensive.replace("ensures iter.all", "assert iter.all").replace("i < result", "i < n"),
          0, "--steps", "1000")
    run(app, error="E_LIMIT")
    build(source, 1)
    run(app)
    clause = next(line for line in source.splitlines() if "ensures iter.all" in line)
    build(source.replace(clause, clause + "\n" + clause), 2)
    run(app)
    obj = Path(work) / "program.o"
    run(cli, "emit-process", flag, src, obj)
    assert obj.stat().st_size > 0
    build(source.replace("prefix(data, 5)", "prefix(data, 0)"), 1)
    run(app, error="E_PRECONDITION")
    build(source.replace("out[11] == 2", "out[11] == 3"), 1)
    run(app, error="E_ASSERT")
    build(source.replace("out[i]", "data[i]"), 0)
    run(app, error="E_POSTCONDITION")
    build(source.replace("range(data.length())", "range(data.length() + 1)"), 0)
    run(app, error="E_INDEX")
    build(source.replace("    var out = data", "    ensures result[0] != data[0]\n    var out = data"), 0)
    run(app, error="E_POSTCONDITION")

    build(source.replace("i % period", "i % (period - 5)"), 0)
    run(app, error="E_DIVIDE_ZERO")

    absent = expensive.replace("iter.all", "not iter.any").replace("0 <= i and i < result", "i < 0 or i >= result")
    build(absent, 1, "-O2", "--steps", "1000")
    run(app)
    build(absent.replace("not iter.any", "iter.any"), 0)
    run(app, error="E_POSTCONDITION")
    build(expensive.replace("iter.all", "not iter.all"), 0)
    run(app, error="E_POSTCONDITION")
    negative = clause.replace("iter.all", "not iter.any").replace("result[i] ==", "result[i] !=")
    build(source.replace(clause, clause + "\n" + negative), 2)
    run(app)
    none_match = source.replace(clause, negative)
    build(none_match.replace("    return out", "    out[11] = 0\n    return out"), 0)
    run(app, error="E_POSTCONDITION")
    build(none_match.replace("i % period", "i % (period - 5)"), 0)
    run(app, error="E_DIVIDE_ZERO")

    witness = """from std import iter

function locate(n: Int, pos: Int) -> Int:
    requires 0 <= pos and pos < n
    ensures iter.any(range(n), i => i == result)
    return pos

@entry
function main():
    assert locate(10000, 5555) == 5555
"""
    build(witness, 1, "--steps", "1000")
    run(app)
    build(witness.replace("iter.any", "not iter.all").replace("i == result", "i != result"), 1, "--steps", "1000")
    run(app)
    build(witness.replace("i == result", "i == n"), 0)
    run(app, error="E_POSTCONDITION")
    inferred = witness.replace("0 <= pos and pos < n", "n >= 4").replace("i == result", "i == n - 2")
    build(inferred, 1, "--steps", "1000")
    run(app)
    build(inferred.replace("i == n - 2", "2 * i == 2 * n - 3"), 0)
    run(app, error="E_POSTCONDITION")
    checked = inferred.replace("Int", "UInt[8]").replace("i == n - 2", "i + 2 == n")
    checked = checked.replace("10000", "255").replace("5555", "0")
    build(checked, 1)
    run(app)
    build(checked.replace("range(n)", "range(n, 0, -1)"), 0)
    run(app, error="E_OVERFLOW")
    build(checked.replace("i + 2 == n", "i - 2 == n - 4"), 0)
    run(app, error="E_OVERFLOW")
    limited = """from std import iter

function at_four(i: Int) -> Bool:
    requires i <= 4
    return i == 4

function test(n: Int) -> Int:
    requires n >= 5
    ensures iter.any(range(n), at_four)
    return n

@entry
function main():
    assert test(10000) == 10000
"""
    build(limited, 1)
    run(app)
    build(limited.replace("i <= 4", "i != 2"), 0)
    run(app, error="E_PRECONDITION")
    place = """from std import iter

function place(data: Array[UInt[8], 12], pos: UInt[64], value: UInt[8]) -> Array[UInt[8], 12]:
    requires pos < data.length()
    ensures iter.any(range(data.length()), i => result[i] == value)
    var out = data
    out[pos] = value
    return out

@entry
function main():
    var data: Array[UInt[8], 12] = Array(1,2,3,4,5,6,7,8,9,10,11,12)
    var out = place(data, 7, 42)
    assert out[7] == 42
"""
    build(place, 1)
    run(app)
    build(place.replace("    return out", "    out[pos] = 0\n    return out"), 0)
    run(app, error="E_POSTCONDITION")

    branched = """from std import iter

function count(n: Int) -> Int:
    requires n >= 0
    ensures iter.all(range(n), i => i < result)
    var total = 0
    for i in range(n):
        if i == 77:
            total = 78
            continue
        total += 1
    return total

@entry
function main():
    assert count(100) == 100
"""
    build(branched, 1)
    run(app)
    build(branched.replace("total = 78", "total = 77"), 0)
    run(app, error="E_POSTCONDITION")
    build(branched.replace("total = 78", "assert i < 77\n            total = 78"), 0)
    run(app, error="E_ASSERT")

    join = """from std import iter

function join_bytes(left: Array[UInt[8], 4], right: Array[UInt[8], 3]) -> Array[UInt[8], 7]:
    ensures iter.all(range(left.length()), i => result[i] == left[i])
    ensures iter.all(range(right.length()), i => result[left.length() + i] == right[i])
    var out: Array[UInt[8], 7] = Array(0, 0, 0, 0, 0, 0, 0)
    for i in range(out.length()):
        if i < left.length():
            out[i] = left[i]
            continue
        out[i] = right[i - left.length()]
    return out

@entry
function main():
    var a: Array[UInt[8], 4] = Array(1, 2, 3, 4)
    var b: Array[UInt[8], 3] = Array(5, 6, 7)
    var joined = join_bytes(a, b)
    assert joined[3] == 4 and joined[4] == 5
"""
    build(join, 2, "-O2")
    run(app)
    build(join.replace("out[i] = left[i]", "out[i] = left[3 - i]"), 0, "-O2")
    run(app, error="E_POSTCONDITION")
    build(join.replace("if i <", "if i == 2:\n            continue\n        if i <"), 0)
    run(app, error="E_POSTCONDITION")
    build(join.replace("if i <", "if i <="), 0)
    run(app, error="E_INDEX")

    shift = """from std import iter

function shift(data: Array[UInt[8], 12], gap: UInt[64]) -> Array[UInt[8], 12]:
    requires gap <= data.length()
    ensures iter.all(range(gap), i => result[i] == data[i])
    ensures iter.all(range(gap, data.length()), i => result[i] == data[i - gap])
    var out = data
    for j in range(data.length(), 0, -1):
        var i = j - 1
        if i < gap:
            continue
        out[i] = out[i - gap]
    return out

@entry
function main():
    var data: Array[UInt[8], 12] = Array(1,2,3,4,5,6,7,8,9,10,11,12)
    var out = shift(data, 3)
    assert out[11] == 9
"""
    build(shift, 2, "-O2")
    run(app)
    forward = shift.replace("for j in range(data.length(), 0, -1):\n        var i = j - 1",
                            "for i in range(data.length()):")
    build(forward, 0, "-O2")
    run(app, error="E_POSTCONDITION")
    build(forward.replace("gap <= data.length()", "gap >= 6 and gap <= data.length()"), 2)
    run(app, error="E_PRECONDITION")

    padded = """from std import iter

function shift(data: Array[UInt[8], 12], gap: UInt[64], fill: UInt[8]) -> Array[UInt[8], 12]:
    requires gap <= data.length()
    ensures iter.all(range(gap), i => result[i] == fill)
    ensures iter.all(range(gap, data.length()), i => result[i] == data[i - gap])
    var out = data
    for j in range(data.length(), 0, -1):
        var i = j - 1
        if i < gap:
            out[i] = fill
            continue
        out[i] = out[i - gap]
    return out

@entry
function main():
    var data: Array[UInt[8], 12] = Array(1,2,3,4,5,6,7,8,9,10,11,12)
    var out = shift(data, 3, 0)
    assert out[0] == 0 and out[11] == 9
"""
    build(padded, 2, "-O2")
    run(app)
    build(padded.replace("out[i] = fill", "out[i] = 1"), 0)
    run(app, error="E_POSTCONDITION")
    unsafe = padded.replace("out[i] = fill", "out[i] = fill + 1 - 1")
    build(unsafe.replace("shift(data, 3, 0)", "shift(data, 3, 255)"), 0)
    run(app, error="E_OVERFLOW")

    pad = """from std import iter

function pad(data: Array[UInt[8], 12], size: UInt[64], fill: UInt[8]) -> Array[UInt[8], 12]:
    requires size <= data.length()
    ensures iter.all(range(size), i => result[i] == data[i])
    ensures iter.all(range(size, data.length()), i => result[i] == fill)
    var out: Array[UInt[8], 12] = array.fill(fill)
    for i in range(size):
        out[i] = data[i]
    return out

@entry
function main():
    var data: Array[UInt[8], 12] = Array(1,2,3,4,5,6,7,8,9,10,11,12)
    var out = pad(data, 3, 0)
    assert out[2] == 3 and out[3] == 0
"""
    build(pad, 2, "-O2")
    run(app)
    build(pad.replace("    return out", "    out[11] = 1\n    return out"), 0, "-O2")
    run(app, error="E_POSTCONDITION")
    build(pad.replace("array.fill(fill)", "array.fill(fill + 1 - 1)").replace("pad(data, 3, 0)", "pad(data, 0, 255)"), 0)
    run(app, error="E_OVERFLOW")

    reset = """from std import iter

function reset(size: UInt[64], fill: UInt[8]) -> Array[UInt[8], 12]:
    requires size <= 12
    ensures iter.all(range(12), i => result[i] == fill)
    var out: Array[UInt[8], 12] = array.fill(fill)
    for i in range(size):
        out[i] = fill
    return out

@entry
function main():
    var out = reset(7, 42)
    assert out[0] == 42 and out[11] == 42
"""
    build(reset, 1, "-O2")
    run(app)
    build(reset.replace("out[i] = fill", "out[i] = 0"), 0, "-O2")
    run(app, error="E_POSTCONDITION")
    overflow = reset.replace("out[i] = fill", "out[i] = fill + 1 - 1")
    build(overflow.replace("reset(7, 42)", "reset(7, 255)"), 0, "-O2")
    run(app, error="E_OVERFLOW")

    pack = """from std import iter

function pack(data: Bytes) -> Bytes:
    requires data.byte_length() <= 12
    ensures result.byte_length() == 12
    ensures iter.all(range(data.byte_length()), i => result[i] == data[i])
    ensures iter.all(range(data.byte_length(), result.byte_length()), i => result[i] == 0)
    var out: Array[UInt[8], 12] = array.fill(0)
    for i in range(data.byte_length()):
        out[i] = data[i]
    return out.to_bytes()

@entry
function main():
    val payload = pack(b"abc")
    assert payload.byte_length() == 12
    assert payload[0] == 97 and payload[2] == 99 and payload[3] == 0
"""
    build(pack, 2, "-O2")
    run(app)
    build(pack.replace("array.fill(0)", "array.fill(255)"), 0, "-O2")
    run(app, error="E_POSTCONDITION")
    build(pack.replace('pack(b"abc")', 'pack(b"abcdefghijklm")'), 2)
    run(app, error="E_PRECONDITION")
    build(pack.replace("<= 12", "<= 13").replace('pack(b"abc")', 'pack(b"abcdefghijklm")'), 0)
    run(app, error="E_INDEX")

    payload = """from std import iter

function window(data: Bytes, first: UInt[64], size: UInt[64]) -> Bytes:
    requires first <= data.byte_length() and size <= data.byte_length() - first
    ensures result.byte_length() == size
    ensures iter.all(range(result.byte_length()), i => result[i] == data[first + i])
    return data[first:first + size]

@entry
function main():
    val payload = window(b"ABhello!", 2, 5)
    assert payload == b"hello"
    assert window(b"AB", 2, 0) == b""
"""
    build(payload, 1, "-O2")
    run(app)
    build(payload.replace("first:first + size", "first:first + size][::-1"), 0, "-O2")
    run(app, error="E_POSTCONDITION")
    build(payload.replace("first + size]", "first + size + 1]"), 0)
    run(app, error="E_POSTCONDITION")
    build(payload.replace("first + size]", "first + size:0]"), 0)
    run(app, error="E_SLICE")

    rejoin = r"""from std import iter

function rejoin(data: Bytes, cut: UInt[64]) -> Bytes:
    requires cut <= data.byte_length()
    ensures result == data
    ensures iter.all(range(result.byte_length()), i => result[i] == data[i])
    return data[:cut] + data[cut:]

@entry
function main():
    val payload = b"ABCD"
    assert rejoin(payload, 2) == payload
    assert rejoin(payload, 0) == payload
    assert rejoin(payload, 4) == payload
    assert rejoin(b"", 0) == b""
"""
    build(rejoin, 1, "-O2")
    run(app)
    build(rejoin.replace("data[:cut] + data[cut:]", "data[cut:] + data[:cut]"), 0, "-O2")
    run(app, error="E_POSTCONDITION")
    build(rejoin.replace("data[:cut] + data[cut:]", "data[:cut + 1] + data[cut + 1:]"), 0)
    run(app, error="E_INDEX")

    payload_line = r"""from std import iter

function payload(line: Bytes) -> Bytes:
    requires line.starts_with(b"GET ")
    requires line.ends_with(b"\r\n")
    ensures result.byte_length() == line.byte_length() - 6
    ensures iter.all(range(result.byte_length()), i => result[i] == line[4 + i])
    return line[4:line.byte_length() - 2]

@entry
function main():
    assert payload(b"GET /index\r\n") == b"/index"
    assert payload(b"GET \r\n") == b""
"""
    build(payload_line, 1, "-O2")
    run(app)
    build(payload_line.replace("4 + i", "3 + i"), 0, "-O2")
    run(app, error="E_POSTCONDITION")
    build(payload_line.replace("GET /index", "PUT /index"), 1)
    run(app, error="E_PRECONDITION")
    build(payload_line.replace(r'ends_with(b"\r\n")', 'ends_with(b"T ")').replace(r"GET /index\r\n", "GET "), 0)
    run(app, error="E_OVERFLOW")

    safe_join = r"""from std import iter

function join(left: Bytes, right: Bytes) -> Bytes:
    requires left.byte_length() <= 8192 and right.byte_length() <= 8192
    requires not left.contains(b"\r\n")
    requires not right.contains(b"\r\n")
    requires not left.ends_with(b"\r")
    ensures not result.contains(b"\r\n")
    ensures iter.all(range(left.byte_length()), i => result[i] == left[i])
    ensures iter.all(range(right.byte_length()), i => result[left.byte_length() + i] == right[i])
    return left + right

@entry
function main():
    assert join(b"ab", b"cd") == b"abcd"
    assert join(b"", b"\n") == b"\n"
"""
    build(safe_join, 2, "-O2")
    run(app)
    crossing = safe_join.replace(r'join(b"", b"\n")', r'join(b"\r", b"\n")')
    build(crossing, 2)
    run(app, error="E_PRECONDITION")
    build(crossing.replace('    requires not left.ends_with(b"\\r")\n', ''), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    header = """from std import iter

function head(data: Bytes) -> Bytes:
    requires data.byte_length() <= 8192
    requires not data.contains(b"aba")
    requires not data.ends_with(b"ab")
    ensures iter.all(range(data.byte_length()), i => result[i] == data[i])
    val line = data + b"aba"
    match line.find(b"aba"):
        case Some(end):
            assert end == data.byte_length()
            return line[:end]
        case None:
            assert false
            return b""

@entry
function main():
    assert head(b"xyz") == b"xyz"
"""
    build(header, 2, "-O2")
    run(app)
    unsafe = header.replace('    requires not data.ends_with(b"ab")', '').replace('b"xyz"', 'b"ab"')
    build(unsafe, 0, "-O2")
    run(app, error="E_ASSERT")

    symbolic_prefix = """from std import iter

function prefix(data: Bytes) -> Bytes:
    ensures result.byte_length() <= data.byte_length()
    ensures iter.all(range(result.byte_length()), i => result[i] == data[i])
    match data.find(b":"):
        case Some(i):
            return data[:i]
        case None:
            return data

@entry
function main():
    assert prefix(b"abc:def:ghi") == b"abc"
    assert prefix(b"abc") == b"abc"
    assert prefix(b":") == b""
"""
    build(symbolic_prefix, 2, "-O2")
    run(app)
    build(symbolic_prefix.replace("return data[:i]", "return data[i:]"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    fields = r"""from std import iter

function widths(data: Bytes) -> Array[UInt[64], 4]:
    requires data.byte_length() == 32
    ensures iter.all(range(4), j => result[j] <= 8)
    var out: Array[UInt[64], 4] = array.fill(0)
    for j in range(0 as UInt[64], 4):
        val lo = j * 8
        val hi = lo + 8
        match data.find(b"\x00", lo, hi):
            case Some(i):
                assert lo <= i and i < hi
                out[j] = i - lo
            case None:
                out[j] = 8
    return out

@entry
function main():
    val sizes = widths(b"abcdefgh\x00bcdefgha\x00cdefghabcdefg\x00")
    assert sizes[0] == 8
    assert sizes[1] == 0
    assert sizes[2] == 1
    assert sizes[3] == 7
"""
    build(fields, 1, "-O2")
    run(app)
    for wrong in (fields.replace("<= 8", "< 8"), fields.replace("i - lo", "i")):
        build(wrong, 0, "-O2")
        run(app, error="E_POSTCONDITION")

    scan = r"""from std import iter

function count_lines(data: Bytes) -> UInt[64]:
    ensures iter.all(range(result), j => j * 2 + 2 <= data.byte_length())
    var start = 0 as UInt[64]
    var count = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(i):
                assert start <= i
                assert not data[start:i].contains(b"\r\n")
                start = i + 2
                count = count + 1
            case None:
                assert not data[start:].contains(b"\r\n")
                start = data.byte_length()
    return count

@entry
function main():
    assert count_lines(b"") == 0
    assert count_lines(b"a\r\nb\r\nc") == 2
    assert count_lines(b"\r\n\r\n") == 2
"""
    build(scan, 1, "-O2")
    run(app)
    build(scan.replace("count + 1", "count + 2"), 0, "-O2")
    run(app, error="E_POSTCONDITION")
    # A stalled scan must not justify removing checks. Do not execute it.
    build(scan.replace("start = i + 2", "start = i"), 0, "-O2")

    prefix = r"""from std import iter

function prefix(data: Bytes) -> Bytes:
    ensures iter.all(range(result.byte_length()), j => result[j] == data[j])
    var start = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(i):
                start = i + 2
            case None:
                break
    return data[:start]

@entry
function main():
    assert prefix(b"x\r\ny") == b"x\r\n"
    assert prefix(b"y") == b""
    assert prefix(b"") == b""
"""
    build(prefix, 1, "-O2")
    run(app)
    # A wrong early return cannot borrow the normal exit's proof.
    build(prefix.replace("break", 'return b"!" + data'), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    nested_scan = r"""from std import iter

function count_records(data: Bytes) -> UInt[64]:
    ensures iter.all(range(result), j => j * 2 + 2 <= data.byte_length())
    var start = 0 as UInt[64]
    var count = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(end):
                var pos = start
                while pos < end:
                    match data.find(b":", pos, end):
                        case Some(sep):
                            assert pos <= sep and sep < end
                            pos = sep + 1
                        case None:
                            break
                assert pos <= end
                if pos > start:
                    count += 1
                start = end + 2
            case None:
                break
    return count

@entry
function main():
    assert count_records(b":\r\n") == 1
    assert count_records(b"plain\r\nkey:value\r\n") == 1
    assert count_records(b"a:b:c\r\nx:y\r\npartial:") == 2
"""
    build(nested_scan, 1, "-O2")
    run(app)
    build(nested_scan.replace("count += 1", "count += 2"), 0, "-O2")
    run(app, error="E_POSTCONDITION")
    build(nested_scan.replace("sep + 1", "sep"), 0, "-O2")

    coordinates = """from std import iter

function grid() -> Array[UInt[64], 12]:
    ensures iter.all(range(0 as UInt[64], 3), r => iter.all(range(0 as UInt[64], 4), c => result[r * 4 + c] == r * 10 + c))
    var out: Array[UInt[64], 12] = array.fill(0)
    for row in range(0 as UInt[64], 3):
        for col in range(0 as UInt[64], 4):
            out[row * 4 + col] = row * 10 + col
    return out

@entry
function main():
    val values = grid()
    assert values[0] == 0
    assert values[5] == 11
    assert values[11] == 23
"""
    build(coordinates, 1, "-O2")
    run(app)
    build(coordinates.replace("row * 10 + col", "row * 11 + col"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    reverse_grid = """from std import iter

function grid(cols: UInt[64]) -> Array[UInt[64], 12]:
    requires cols <= 4
    ensures iter.all(range(0 as UInt[64], 3 * cols), k => result[k] == k)
    ensures iter.all(range(3 * cols, 12), k => result[k] == 99)
    var out: Array[UInt[64], 12] = array.fill(99)
    for row in range(0 as UInt[64], 3):
        for col in range(cols):
            val k = (2 - row) * cols + col
            out[k] = k
    return out

@entry
function main():
    val empty = grid(0)
    val part = grid(2)
    val full = grid(4)
    assert empty[0] == 99 and empty[11] == 99
    assert part[5] == 5 and part[6] == 99
    assert full[0] == 0 and full[11] == 11
"""
    build(reverse_grid, 2, "-O2")
    run(app)
    build(reverse_grid.replace("2 - row", "1 - row"), 0, "-O2")
    run(app, error="E_OVERFLOW")

    weights = """from std import iter

function weights(n: UInt[64]) -> Array[UInt[64], 10]:
    requires n <= 10
    ensures iter.all(range(0 as UInt[64], n), i => result[i] <= 20)
    var out: Array[UInt[64], 10] = array.fill(0)
    for i in range(n):
        out[i] = i * (n - 1 - i)
    return out

@entry
function main():
    val empty = weights(0)
    assert empty[0] == 0
    val values = weights(10)
    assert values[0] == 0
    assert values[4] == 20
    assert values[5] == 20
    assert values[9] == 0
"""
    build(weights, 1, "-O2")
    run(app)
    build(weights.replace("<= 20", "<= 19"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    distances = """from std import iter

function distances(center: Int[64]) -> Array[Int[64], 9]:
    requires center >= 0
    requires center <= 8
    ensures iter.all(range(0 as UInt[64], 9), i => result[i] >= 0)
    ensures iter.all(range(0 as UInt[64], 9), i => result[i] <= 64)
    var out: Array[Int[64], 9] = array.fill(0)
    for i in range(0 as Int[64], 9):
        val delta = i - center
        out[i] = delta * delta
    return out

@entry
function main():
    val edge = distances(0)
    assert edge[8] == 64
    val values = distances(3)
    assert values[0] == 9
    assert values[3] == 0
    assert values[8] == 25
"""
    build(distances, 2, "-O2")
    run(app)
    build(distances.replace("delta * delta", "delta * delta + 1"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    scores = """from std import iter

function scores(left: Int[64], right: Int[64]) -> Array[Int[64], 9]:
    requires left >= 0
    requires left <= 8
    requires right >= 0
    requires right <= 8
    ensures iter.all(range(0 as UInt[64], 9), i => result[i] >= 0)
    ensures iter.all(range(0 as UInt[64], 9), i => result[i] <= 128)
    var out: Array[Int[64], 9] = array.fill(0)
    for i in range(0 as Int[64], 9):
        val a = i - left
        val b = i - right
        out[i] = a * a + b * b
    return out

@entry
function main():
    val edge = scores(0, 0)
    assert edge[8] == 128
    val values = scores(0, 8)
    assert values[0] == 64
    assert values[4] == 32
    assert values[8] == 64
"""
    build(scores, 2, "-O2")
    run(app)
    build(scores.replace("a * a + b * b", "a * a + b * b + 1"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    # HTTP/2 layout: three length bytes, then six more header bytes.
    frame = r"""from std import iter

function size(data: Bytes, offset: UInt[64]) -> UInt[64]:
    requires offset <= data.byte_length()
    requires data.byte_length() - offset >= 3
    return (data[offset] as UInt[64]) * 65536 + (data[offset + 1] as UInt[64]) * 256 + (data[offset + 2] as UInt[64])

function payload(data: Bytes, offset: UInt[64]) -> Bytes:
    requires offset <= data.byte_length()
    requires data.byte_length() - offset >= 9
    requires size(data, offset) <= data.byte_length() - offset - 9
    ensures result.byte_length() == size(data, offset)
    ensures iter.all(range(result.byte_length()), i => result[i] == data[offset + 9 + i])
    val start = offset + 9
    return data[start:start + size(data, offset)]

@entry
function main():
    assert payload(b"X\x00\x00\x03\x00\x00\x00\x00\x00\x01abc!", 1) == b"abc"
    assert payload(b"\x00\x00\x00\x00\x00\x00\x00\x00\x01", 0) == b""
"""
    build(frame, 1, "-O2")
    run(app)
    build(frame.replace("val start = offset + 9", "val start = offset + 8"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    # The standard read must preserve the same frame and guard semantics.
    field_expr = frame.split("    return ", 1)[1].splitlines()[0]
    wire = frame.replace(field_expr, "data.read_be_at::[UInt[24]](offset).value_or(0) as UInt[64]")
    build(wire, 1, "-O2")
    run(app)
    build(wire.replace("val start = offset + 9", "val start = offset + 8"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    tagged = r"""from std import iter

function packet(tag: UInt[24], body: Bytes) -> Bytes:
    requires body.byte_length() <= 65535
    ensures result.byte_length() == body.byte_length() + 4
    ensures result.read_be_at::[UInt[24]](1).value_or(0) == tag
    ensures iter.all(range(body.byte_length()), i => result[4 + i] == body[i])
    return b"X" + tag.to_be_bytes() + body

@entry
function main():
    assert packet(66051, b"abc") == b"X\x01\x02\x03abc"
    assert packet(0, b"") == b"X\x00\x00\x00"
"""
    build(tagged, 1, "-O2")
    run(app)
    build(tagged.replace("to_be_bytes", "to_le_bytes"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    packed = r"""from std import iter

function packet(tag: UInt[3], body: Bytes) -> Bytes:
    requires body.byte_length() <= 31
    ensures result.byte_length() == body.byte_length() + 1
    ensures (result[0] >> 5) == (tag as UInt[8])
    ensures ((result[0] & 31) as UInt[64]) == body.byte_length()
    ensures iter.all(range(body.byte_length()), i => result[1 + i] == body[i])
    val size = body.byte_length().try_as::[UInt[8]]().ok().value_or(0)
    val header = ((tag as UInt[8]) << 5) | size
    return header.to_be_bytes() + body

@entry
function main():
    assert packet(5, b"abc") == b"\xa3abc"
    assert packet(0, b"") == b"\x00"
"""
    build(packed, 1, "-O2")
    run(app)
    build(packed.replace("<< 5", "<< 4"), 0, "-O2")
    run(app, error="E_POSTCONDITION")

    # Changing only the body of a captured predicate must invalidate the
    # caller's optimized object. Restoring it should enable elision again.
    src.write_text(source)
    with subprocess.Popen([cli, "build", "--session", flag, src, app], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as session:
        try:
            for index, code in enumerate((source, source.replace("i % period", "(i + 1) % period"), source,
                                          none_match, none_match.replace("!=", "=="), none_match)):
                if index:
                    src.write_text(code)
                    session.stdin.write("\n")
                    session.stdin.flush()
                count = int(code in (source, none_match))
                for line in session.stdout:
                    assert not line.startswith("error["), line
                    if line.startswith("Proven range postconditions removed:"):
                        assert line.strip().endswith(f": {count}"), line
                        break
                else:
                    raise AssertionError("build session ended early")
                run(app, error=None if count else "E_POSTCONDITION")
        finally:
            session.stdin.write(":quit\n")
            session.stdin.flush()
            session.wait(timeout=15)
        assert session.returncode == 0
