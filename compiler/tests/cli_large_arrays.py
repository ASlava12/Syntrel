"""Large fixed arrays use shared immutable slots, without a List wire prefix."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, expected="", error=None):
    p = subprocess.run([cli, *args], text=True, capture_output=True, timeout=60)
    assert p.returncode == int(error is not None), (args[:4], p.returncode, p.stderr[:500])
    assert (error in p.stderr if error else not p.stderr), (args[:4], p.stderr[:500])
    if expected is not None:
        assert p.stdout == expected, (args[:4], len(p.stdout), p.stdout[:120])
    return p


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "arrays.lsyn"
    binary = Path(work) / "arrays"
    src.write_text("""function name() -> Text:
    var a = array.fill("hello", 5000)
    val old = a
    a[100] = "world"
    val table = [old, a]
    return table[0][100] + " " + table[1][100]

function sample() -> Int:
    var source = array.fill([1, 2, 3], 5000)
    val before = source
    source[4111][1] = 40
    return source[4111][1] + before[4111][1]

function bounded() -> Int:
    val big = array.fill(42, 4294967295)
    return big[0]

function shared() -> Int:
    val block = array.fill(42, 5000)
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => block[4])
        val second = group.spawn(() => block[4999])
        (group.join(first), group.join(second))
    return a + b

function answer() -> Int:
    var xs = array.fill(12, 65537)
    val ys = xs
    xs[65536] = 30
    assert xs != ys
    assert xs.length() == 65537
    assert xs[65535:] == [12, 30]
    return ys[65536] + xs[65536]

function square() -> Int:
    var rows = array.fill(array.fill(2, 64), 64)
    rows[55][33] = 40
    return rows[55][33] + rows[54][33]

function identity(a: Array[UInt[8], 4096]) -> Array[UInt[8], 4096]:
    return a

@entry
function main():
    assert answer() == 42
    assert name() == "hello world"
    assert sample() == 42
    assert shared() == 84
    assert square() == 42
    val b: Array[UInt[8], 4096] = array.fill(97, 4096)
    val raw = b.to_bytes()
    assert raw.byte_length() == 4096
    match raw.to_array(4096):
        case Some(a):
            assert identity(a) == b
        case None:
            assert false
    match b[:].to_array(4096):
        case Some(a):
            assert a.to_bytes() == raw
        case None:
            assert false
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)
    for mode in ("run", "jit"):
        run(mode, "--list-elements", "65536", src, "bounded", error="error[E_LIMIT]")
        run(mode, "--list-live-bytes", "4096", src, "answer", error="error[E_LIMIT]")
        run(mode, src, "identity", "Array(1)", error="error[E_ARGUMENT]")

    # Inferred lengths use the same checked conversion and fill operations.
    src.write_text("""const WIDTH = 16
const HEIGHT = 12
type Frame = Array[UInt[8], WIDTH * HEIGHT]
val pixels: Frame = array.fill(0)
assert pixels.length() == 192
function make[T](v: T) -> Array[T, 3]:
    return array.fill(v)
assert make(4) == Array(4, 4, 4)
function convert(data: Bytes) -> Option[Array[UInt[8], 2]]:
    return data.to_array()
assert convert(b"ab") == Some(Array(97 as UInt[8], 98))
assert convert(b"x") == None
val a: Option[Array[UInt[8], 2]] = [1, 2].to_array()
assert a == Some(Array(1 as UInt[8], 2))
val b: Option[Array[Int, 0]] = [].to_array()
assert b == Some(array.fill(2, 0))
val c: Array[Int, 0] = array.fill(42)
assert c.length() == 0
type Row = Array[UInt[8], 4]
const ZEROS: Row = array.fill(0)
function check(row: Row) -> UInt[8]:
    return row[3]
assert check(array.fill(7)) == 7
val matrix: Array[Row, 2] = array.fill(array.fill(8))
assert matrix[1][3] == 8
val wrapped: Option[Row] = Some(array.fill(4))
assert wrapped == Some(array.fill(4 as UInt[8], 4))
val packet: Option[Row] = b"abcd".to_array()
assert packet.map(x => x.to_bytes()) == Some(b"abcd")
val values: List[UInt[8]] = [0, 1, 2]
val missing: Option[Row] = values.to_array()
assert missing == None
assert ZEROS[3] == 0
var rows: List[Row] = []
rows.append(array.fill(6))
assert rows[0][3] == 6
struct Block:
    data: Row
val block = Block(array.fill(2))
assert block.data[3] == 2
function bump(inout calls: Int) -> Int:
    calls += 1
    return calls
var calls = 0
val filled: Array[Int, 3] = array.fill(bump(inout calls))
assert filled == Array(1, 1, 1)
val zero: Array[Int, 0] = array.fill(bump(inout calls))
assert zero.length() == 0
assert calls == 2
function read(inout calls: Int) -> Bytes:
    calls += 1
    return b"ab"
val outcome: Option[Array[UInt[8], 2]] = read(inout calls).to_array()
assert outcome != None
assert calls == 3
function first(data: Bytes) -> Option[UInt[8]]:
    val row: Row = data.to_array()?
    return Some(row[0])
assert first(b"abc") == None
assert first(b"abcd") == Some(97 as UInt[8])
val big: Array[UInt[8], 5000] = array.fill(123)
val roundtrip: Option[Array[UInt[8], 5000]] = big.to_bytes().to_array()
assert roundtrip == Some(big)
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    for code, error in [
        ("val x = array.fill(0)", "E_INFER"),
        ("val x = [1].to_array()", "E_INFER"),
        ('val x = b"abc".to_array()', "E_INFER"),
        ("val x: Array[Int, 3] = array.fill(1, 2)", "E_TYPE"),
        ("val x: Option[Array[Int, 3]] = [1, 2].to_array(2)", "E_TYPE"),
        ('val x: Option[Array[Int, 2]] = b"ab".to_array()', "E_TYPE"),
        ("val x: Option[Array[UInt[8], 1]] = [256].to_array()", "E_LITERAL"),
        ("val x: Array[Int, 2] = array.fill()", "E_ARGUMENT"),
        ("val x: Option[Array[Int, 2]] = [1].to_array(1, 2)", "E_ARGUMENT"),
        ("function f(x: Result[Int, ConversionError]) -> Array[Result[Int, ConversionError], 0]:\n"
         "    return array.fill(x)", "E_MUST_USE"),
        ("function f(x: List[Result[Int, ConversionError]]) -> Option[Array[Result[Int, ConversionError], 2]]:\n"
         "    return x.to_array()", "E_MUST_USE"),
    ]:
        src.write_text(code + "\n")
        run("check", src, error=f"error[{error}]")

    # A constructor with distinct literals must not expand into thousands
    # of independent native calls and live temporary registers.
    for count, syntax in [(4097, "Array({})"), (65537, "[{}]")]:
        values = syntax.format(", ".join(map(str, range(count))))
        src.write_text(f"function last() -> Int:\n    val a = {values}\n    return a[{count-1}]\n")
        for mode in ("run", "jit"):
            run(mode, src, "last", expected=f"{count-1}\n")

    # Nested literal rows share the packed constant path for lists and arrays.
    rows = ', '.join(f'({i}, ({-i}, "ключ{i}"))' for i in range(2048))
    src.write_text(f"""val rows = [{rows}]
val fixed = Array({rows})
assert rows.length() == 2048
for i in [0, 1, 255, 256, 1024, 2047]:
    assert rows[i] == (i, (-i, f"ключ{{i}}"))
    assert fixed[i] == rows[i]
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
        run(mode, "--list-elements", "2047", src, error="error[E_LIMIT]")
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    # A nonliteral leaf late in the sequence keeps all calls in source order.
    items = ["(0, 0)"] * 254 + ["(1, mark(inout log, 1))", "(2, mark(inout log, 2))"]
    src.write_text("""function mark(inout log: List[Int], n: Int) -> Int:
    log.append(n)
    return n

var log: List[Int] = []
val rows = [""" + ", ".join(items) + """]
assert log == [1, 2]
assert rows[255] == (2, 2)
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    # Several calls split a large literal into several packed runs.
    values = [f'({i}, "row{i}", {i})' for i in range(1536)]
    for i in (0, 64, 65, 777, 1535):
        values[i] = f'(mark(inout seen, {i}), "row{i}", {i})'
    values[512] = '(choose(flag), "row512", 512)'
    rows = ", ".join(values)
    src.write_text(f"""function mark(inout log: List[Int], value: Int) -> Int:
    log.append(value)
    return value

function choose(flag: Bool) -> Int:
    if flag:
        return 512
    return 0

function check(flag: Bool):
    var seen: List[Int] = []
    val data = [{rows}]
    assert seen == [0, 64, 65, 777, 1535]
    val fixed = Array({rows})
    assert seen == [0, 64, 65, 777, 1535, 0, 64, 65, 777, 1535]
    for i in range(0, 1536):
        assert data[i] == fixed[i]
        assert data[i] == (i, f"row{{i}}", i)

check(true)
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
        run(mode, "--list-elements", "1535", src, error="error[E_LIMIT]")
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    # Propagation changes blocks. Keep earlier runs alive only on success.
    values = [f"({i}, {i})" for i in range(512)]
    values[256] = "(checked(n)?, 256)"
    values[400] = "(late(n), 400)"
    src.write_text(f"""function checked(n: Int) -> Result[Int, Text]:
    if n < 0:
        return Err("invalid")
    return Ok(n + 256)

function late(n: Int) -> Int:
    assert n >= 0
    return n + 400

function test(n: Int) -> Result[Int, Text]:
    val rows = [{", ".join(values)}]
    return Ok(rows[256][0] + rows[400][0])

assert test(-1) == Err("invalid")
assert test(5) == Ok(666)
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    # Reversed named fields of the same type must follow storage order.
    spans = [f'Span(stop = {i+3}, start = {i}, width = 3)' for i in range(1536)]
    spans[320] = 'Span(stop = 323, start = 320)'
    spans[777] = 'Span(stop = mark(inout seen, 780), start = mark(inout seen, 777), width = 3)'
    records = [f'record(z = "key{i}", a = Pair({i}, {i+1}))' for i in range(256)]
    src.write_text(f"""struct Span:
    start: Int
    stop: Int
    width: Int = stop - start
    invariant start <= stop and width > 0

struct Pair[T]:
    first: T
    last: T

function mark(inout seen: List[Int], n: Int) -> Int:
    seen.append(n)
    return n

var seen: List[Int] = []
val spans = [{", ".join(spans)}]
val fixed = Array({", ".join(spans)})
assert seen == [780, 777, 780, 777]
val records = [{", ".join(records)}]
for i in range(0, 1536):
    assert spans[i] == Span(i, i + 3, 3)
    assert spans[i] == fixed[i]
for i in range(0, 256):
    assert records[i].a == Pair(i, i + 1)
    assert records[i].z == f"key{{i}}"
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    # Use declaration order for chains of defaults even when explicit
    # arguments are supplied in reverse. One row overrides the middle link.
    rows = [f'Row(id = {i}, name = "item{i}")' for i in range(1024)]
    rows[512] = 'Row(id = 512, label = "custom", name = "item512")'
    rows[777] = 'Row(id = 777, name = "item777", weight = 4)'
    src.write_text(f"""struct Row[T]:
    name: Text
    id: T
    alias: T = id
    label: Text = name
    display: Text = label
    weight: UInt[8] = 3
    active: Bool = true
    invariant weight > 0

val rows = [{", ".join(rows)}]
val fixed = Array({", ".join(rows)})
for i in range(0, 1024):
    assert rows[i] == fixed[i]
    assert rows[i].active and rows[i].alias == i
    assert rows[i].name == f"item{{i}}"
    if i == 512:
        assert rows[i].display == "custom"
    else:
        assert rows[i].display == rows[i].name
    if i == 777:
        assert rows[i].weight == 4
    else:
        assert rows[i].weight == 3
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    # Keep both the constructor site and the initializer site for failures.
    for definition, valid, invalid, error, location in [
        ("    value: Int = 3\n    invariant n <= value", "Row(1)", "Row(5)", "E_INVARIANT", "134:5"),
        ("    value: Int = 8 // n", "Row(1, 8)", "Row(0)", "E_DIVIDE_ZERO", "3:20"),
    ]:
        rows = [valid] * 256
        rows[128] = invalid
        src.write_text(f"struct Row:\n    n: Int\n{definition}\nval rows = [\n    " +
                       ",\n    ".join(rows) + "\n]\nassert rows.length() == 256\n")
        for mode in ("start", "start-jit"):
            failure = run(mode, src, error=f"error[{error}]")
            assert f"arrays.lsyn:{location}" in failure.stderr, failure
        run("build", "-O2", src, binary, expected=None)
        failure = subprocess.run([binary], text=True, capture_output=True, timeout=30)
        assert failure.returncode == 1 and f"error[{error}]" in failure.stderr, failure
        assert f"arrays.lsyn:{location}" in failure.stderr, failure

    # Invalid constant rows are runtime checks, even in otherwise packable runs.
    spans = ['Span(1, 2)'] * 256
    spans[128] = 'Span(stop = 1, start = 2)'
    source = """struct Span:
    start: Int
    stop: Int
    invariant start <= stop

function count(enabled: Bool) -> UInt[64]:
    if not enabled:
        return 0
    val rows = [
        """ + ",\n        ".join(spans) + """
    ]
    return rows.length()

assert count(false) == 0
"""
    src.write_text(source)
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)
    src.write_text(source + "assert count(true) == 256\n")
    line = source[:source.index(spans[128])].count("\n") + 1
    for mode in ("start", "start-jit"):
        failure = run(mode, src, error="error[E_INVARIANT]")
        assert f"arrays.lsyn:{line}:9" in failure.stderr, failure
    run("build", "-O2", src, binary, expected=None)
    failure = subprocess.run([binary], text=True, capture_output=True, timeout=30)
    assert failure.returncode == 1 and "E_INVARIANT" in failure.stderr, failure
    assert f"arrays.lsyn:{line}:9" in failure.stderr, failure

    # Sum values retain the concrete tag and the selected fields only.
    events = []
    for i in range(1024):
        if i % 4 == 0:
            events.append("Event.Empty")
        elif i % 4 == 1:
            events.append(f'Event.Data(code = {i+1}, payload = Some("id{i}"), id = {i})')
        elif i % 4 == 2:
            events.append(f"Event.Skip({i})")
        else:
            events.append(f"Event.Data({i}, {i+1}, None)")
    items = ", ".join(events)
    events[509] = 'Event.Data(code = mark(inout seen, 510), payload = Some("id509"), id = mark(inout seen, 509))'
    src.write_text(f"""enum Event[T]:
    Empty
    Data(id: Int, code: Int, payload: T)
    Skip(n: Int)

function mark(inout seen: List[Int], n: Int) -> Int:
    seen.append(n)
    return n

var seen: List[Int] = []
val events: List[Event[Option[Text]]] = [{", ".join(events)}]
assert seen == [510, 509]
val fixed: Array[Event[Option[Text]], 1024] = Array({items})
for i in range(0, 1024):
    assert events[i] == fixed[i]
    if i % 4 == 0:
        assert events[i] == Event.Empty
    elif i % 4 == 1:
        assert events[i] == Event.Data(i, i + 1, Some(f"id{{i}}"))
    elif i % 4 == 2:
        assert events[i] == Event.Skip(i)
    else:
        assert events[i] == Event.Data(i, i + 1, None)
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
        run(mode, "--list-elements", "1023", src, error="error[E_LIMIT]")
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    # A dynamic payload remains a call between literal runs. Both Ok and
    # Err values must still reach a consumer.
    results = [f"Ok({i})" if i % 2 == 0 else f'Err("bad{i}")' for i in range(512)]
    results[256] = "Ok(mark(inout seen, 256))"
    src.write_text(f"""function mark(inout seen: List[Int], i: Int) -> Int:
    seen.append(i)
    return i

var seen: List[Int] = []
val results: List[Result[Int, Text]] = [{", ".join(results)}]
assert seen == [256]
var n = 0
for result in results:
    match result:
        case Ok(v):
            assert n % 2 == 0 and v == n
        case Err(reason):
            assert n % 2 == 1 and reason == f"bad{{n}}"
    n += 1
assert n == 512
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)
    src.write_text("val unused: List[Result[Int, Text]] = [" + ", ".join(["Ok(1)"] * 256) + "]\n")
    run("check", src, error="error[E_MUST_USE]")

    # MIR prohibits callable and shared constants even in inactive variants.
    empty = ", ".join(["None"] * 256)
    src.write_text(f"""val flags: List[Option[(Int) -> Int effects []]] = [{empty}]
assert flags[255].is_none()
val refs: List[Option[Shared[Int]]] = [{empty}]
assert refs[255].is_none()
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    # Ragged lists, inline fixed arrays and an indirect array of arrays.
    rows = ["[]", "[1, 2]"] * 128
    mixed = ["[0]"] * 256
    for i in (65, 195):
        mixed[i] = f"[mark(inout seen, {i})]"
    labels = ["None", 'Some(["привет", "世界"])'] * 128
    packets = ["Array(0, 1, 2, 3)"] * 256
    matrix = [f"Array({i}, 1, 2, 3, 4, 5, 6, 7)" for i in range(600)]
    src.write_text(f"""function table() -> List[List[Int]]:
    return [{", ".join(rows)}]

function mark(inout seen: List[Int], i: Int) -> Int:
    seen.append(i)
    return i

var rows = table()
val saved = rows
rows[1][0] = 777
assert rows[1][0] == 777 and saved[1][0] == 1
assert table() == saved and saved[0].length() == 0
var packets: List[Array[UInt[8], 4]] = [{", ".join(packets)}]
val original = packets
packets[0][0] = 255
assert original[0][0] == 0 and packets[0][0] == 255
val matrix: Array[Array[Int, 8], 600] = Array({", ".join(matrix)})
assert matrix[599][0] == 599 and matrix[0][7] == 7
var seen: List[Int] = []
val mixed = [{", ".join(mixed)}]
assert seen == [65, 195]
assert mixed[65] == [65] and mixed[195] == [195] and mixed[196] == [0]
val labels: List[Option[List[Text]]] = [{", ".join(labels)}]
var i = 0
for label in labels:
    match label:
        case Some(words):
            assert i % 2 == 1 and words == ["привет", "世界"]
        case None:
            assert i % 2 == 0
    i += 1
assert i == 256
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", "-O2", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)

    rows = ["[]"] * 255 + ["[" + ", ".join(map(str, range(300))) + "]"]
    src.write_text(f"""val rows: List[List[Int]] = [{", ".join(rows)}]
assert rows[255][299] == 299
""")
    for mode in ("start", "start-jit"):
        run(mode, "--list-elements", "300", src)
        run(mode, "--list-elements", "299", src, error="error[E_LIMIT]")
        run(mode, "--list-live-bytes", "4096", src, error="error[E_LIMIT]")

    # Check exact CLI round trips, including elements with variable wire size.
    for elem, item in [("UInt[8]", "37"), ("Int", "-22"), ("Text", '"cat"'),
                       ("List[Int]", "[11]"), ("Array[Int, 2]", "Array(1, 2)")]:
        ty = f"Array[{elem}, 4096]"
        src.write_text(f"function echo(a: {ty}) -> {ty}:\n    return a\n")
        argument = "Array(" + ",".join([item] * 4096) + ")"
        spelling = "Array[Int, 2](1, 2)" if elem.startswith("Array") else item
        expected = ty + "(" + ", ".join([spelling] * 4096) + ")\n"
        for mode in ("run", "jit"):
            run(mode, src, "echo", argument, expected=expected)
