"""Cross-engine tests of explicit Iterator cursors and opaque core state."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, sample = sys.argv[1:]


def execute(path, expected, error=None, *, flags=()):
    binary = root / path.stem
    subprocess.run([cli, "build", *flags, path, binary], check=True, timeout=30)
    for command in ([cli, "start", *flags, path], [cli, "start-jit", *flags, path], [binary]):
        p = subprocess.run(command, input=b"", capture_output=True, timeout=15)
        if p.stdout != expected or p.returncode != int(error is not None) or (
                error not in p.stderr if error else p.stderr):
            raise AssertionError((command, p.returncode, p.stdout, p.stderr))


def reject(source, code):
    path = root / "bad.lsyn"
    path.write_text(source)
    p = subprocess.run([cli, "check", path], capture_output=True, timeout=10)
    if p.returncode != 1 or code not in p.stderr:
        raise AssertionError((source, code, p.returncode, p.stderr))
    return p.stderr


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    execute(Path(__file__).parent / "fixtures" / "case_guards.lsyn", b"")
    reject("""if case Some(n) = Some(2) if n:
    pass
""", b"E_TYPE")
    reject("""val items: List[Option[Result[Int, Text]]] = [None, Some(Err("bad"))]
for case Some(item) in items if item.is_ok():
    ignore item
""", b"E_MUST_USE")
    reject("""function bad(input: Option[Result[Int, Text]]):
    while case Some(item) = input if item.is_ok():
        ignore item
        break
""", b"E_MUST_USE")
    reject("""function bad(input: Result[Int, Text]):
    if case Ok(n) = input if n > 0:
        pass
""", b"E_MUST_USE")
    reject("""function bad(item: Option[Int]) -> Int:
    return if case n = item if n.is_some():
        1
""", b"E_MATCH")
    reject("""if case Some(n) = Some(3) if n > 5:
    pass
elif n == 3:
    pass
""", b"E_NAME")
    execute(Path(__file__).parent / "fixtures" / "for_from.lsyn", b"")
    reject("""for item from [1, 2]:
    break
""", b"expects Option[T]")
    reject("""enum Fake:
    Some(n: Int)
    None

for item from Fake.Some(1):
    break
""", b"expects Option[T]")
    reject("""val step: Result[Option[Int], Text] = Ok(None)
for item from step:
    break
""", b"Use ? to propagate")
    reject("""val step: Option[Result[Int, Text]] = Some(Ok(1))
for _ from step:
    break
""", b"E_MUST_USE")
    reject("""val step: Option[(Int, Result[Int, Text])] = Some((2, Ok(1)))
for (n, _) from step:
    break
""", b"E_MUST_USE")
    reject("""val step: Option[Result[Int, Text]] = Some(Ok(1))
for case Ok(n) from step:
    break
""", b"loop pattern may discard a Result")
    reject("""for item from Some(1):
    break
ignore item
""", b"E_NAME")
    execute(Path(__file__).parent / "fixtures" / "for_case.lsyn", b"")
    reject("""for case Some(n) in [None, Some(1)]:
    pass
ignore n
""", b"E_NAME")
    reject("""for case Some(n) = [Some(1)]:
    pass
""", b"E_SYNTAX")
    reject("""for case Ok(line) in stdin.lines():
    ignore line
""", b"E_MUST_USE")
    for pattern in ("(_, Some(Ok(n)))", "(1, Some(n))", "(_, None)"):
        reject(f"""val rows: List[Option[Result[Int, Text]]] = [None, Some(Err("bad"))]
for case {pattern} in enumerate(rows):
    pass
""", b"loop pattern may discard a Result")
    reject("""val rows: List[Option[Result[Int, Text]]] = [Some(Ok(1)), Some(Err("bad"))]
for case Some(n) in rows:
    ignore n
    break
""", b"unvisited Result-bearing elements")
    reject("""function bad(items: List[(Option[Result[Int, Text]], Option[Result[Int, Text]])]):
    for case (Some(a), Some(b)) in items:
        ignore a
        ignore b
""", b"loop pattern may discard a Result")
    execute(Path(sample), "2 apple\n3 pear\n0 🌳 1 猫\n".encode())
    step = root / "next.lsyn"
    step.write_text("""from std import iter, text

struct Countdown:
    n: Int

impl Iterator[Int] for Countdown:
    function next(self: Self) -> Option[(Int, Self)]:
        ignore stdout.write_line(f"{self.n}")
        if self.n <= 0:
            return None
        return Some((self.n, Countdown(self.n - 1)))

function first_two[C: Iterator[Int]](inout cursor: C) -> Option[(Int, Int)]:
    val first = iter.next(inout cursor)?
    val second = iter.next(inout cursor)?
    return Some((first, second))

function double(x: Int) -> Int:
    assert x < 3
    return 2 * x

@entry
function main() -> ExitStatus:
    var countdown = Countdown(3)
    val saved = countdown
    assert first_two(inout countdown) == Some((3, 2))
    assert countdown.n == 1 and saved.n == 3
    assert first_two(inout countdown) == None
    assert countdown.n == 0
    assert iter.next(inout countdown) == None
    assert countdown.n == 0
    var empty = Countdown(-1)
    assert iter.next(inout empty) == None
    assert empty.n == -1
    var sequence = iter.map(range(1000000000), double).iter()
    assert first_two(inout sequence) == Some((0, 2))
    assert iter.next(inout sequence) == Some(4)
    var words = text.split_whitespace("a  猫　🌳")
    assert iter.next(inout words) == Some("a")
    var other = words
    assert iter.next(inout words) == Some("猫")
    assert iter.next(inout words) == Some("🌳")
    assert iter.next(inout words) == None
    assert iter.next(inout other) == Some("猫")
    val items: List[Option[Int]] = [None, Some(5)]
    var values = items.iter()
    assert iter.next(inout values) == Some(None)
    assert iter.next(inout values) == Some(Some(5))
    assert iter.next(inout values) == None
    return ExitStatus(0)
""")
    # One method call per request, including repeated reads after exhaustion.
    execute(step, b"3\n2\n1\n0\n0\n-1\n", flags=("--steps", "5000"))
    reject(step.read_text().replace("    val first =", "    effects [mutate]\n    val first =", 1),
           b"may have effect 'io'")
    reject("""from std import iter
val c = range(3).iter()
ignore iter.next(inout c)
""", b"E_MUTABILITY")
    reject("""from std import iter
var c = range(3).iter()
ignore iter.next(c)
""", b"Use 'inout c'")
    reject("""from std import iter
var data = [1, 2]
ignore iter.next(inout data)
""", b"var cursor = source.iter()")
    message = reject("""from std import iter
var n = 3
ignore iter.next(inout n)
""", b"Iterator[T]")
    assert b"source.iter()" not in message
    message = reject("""function next[C: Iterator[T], T](inout c: C) -> Option[T]:
    return None
var data = [1, 2]
ignore next(inout data)
""", b"Iterator[T]")
    assert b"source.iter()" not in message
    reject("""from std import iter
val items: List[Result[Int, Text]] = [Err("bad")]
var c = items.iter()
ignore iter.next(inout c)
""", b"E_MUST_USE")
    source = root / "cursors.lsyn"
    source.write_text('''struct Countdown:
    n: Int
impl Iterator[Int] for Countdown:
    function next(self: Self) -> Option[(Int, Self)]:
        if self.n == 0:
            return None
        return Some((self.n, Countdown(self.n - 1)))
struct Counter:
    start: Int
impl Iterable[Countdown] for Counter:
    function iter(self: Self) -> Countdown:
        return Countdown(self.start)

function first[S: Iterable[C], C: Iterator[T], T](source: S, fallback: T) -> T:
    match source.iter().next():
        case Some((item, _)):
            return item
        case None:
            return fallback

function make(inout calls: UInt[64]) -> Enumerated[Counter]:
    calls += 1
    return enumerate(Counter(2), calls)

function consume(data: List[Result[Int, Text]]) -> UInt[64]:
    var total: UInt[64] = 0
    for (i, item) in enumerate(data).iter():
        ignore item
        total += i
    return total

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    val input: List[Result[Int, Text]] = [Ok(2), Err("a")]
    assert consume(input) == 1
    val empty = array.fill("unused", 0)
    for n in empty.iter():
        return Ok(ExitStatus(1))
    var calls: UInt[64] = 0
    val cursor = enumerate(make(inout calls), 100).iter()
    assert calls == 1
    assert first("🌳x", 'a') == '🌳'
    assert first(empty, "fallback") == "fallback"
    val initial: (UInt[64], Int) = (0, 0)
    assert first(enumerate(Counter(3), 9), initial) == (9, 3)
    for (x, (y, z)) in cursor:
        stdout.write_line(f"{x} {y} {z}")?
    var bytes: UInt[64] = 0
    for byte in b"ab".iter():
        bytes += byte as UInt[64]
    assert bytes == 195
    var words: List[Text] = ["only"]
    val snapshot = words.iter()
    words.append("later")
    for word in snapshot:
        assert word == "only"
    val limit: UInt[64] = 18446744073709551615
    for (last, c) in enumerate("🌳", limit).iter():
        assert last == limit
    for (last, c) in enumerate("aa", limit).iter():
        break
    return Ok(ExitStatus(0))
''')
    expected = b"100 1 2\n101 2 1\n"
    execute(source, expected)
    source.write_text(source.read_text().replace("        break", "        continue"))
    execute(source, expected, b"E_OVERFLOW")
    reject('''function bad() -> SequenceCursor[Text, Char]:
    return SequenceCursor("🌳", 1)
''', b"E_VISIBILITY")
    reject('''function bad() -> UInt[64]:
    return "a".iter().position
''', b"E_VISIBILITY")
    reject('''function bad() -> Int:
    ignore "a".iter(1)
    return 0
''', b"E_ARGUMENT")
    reject('''function bad(data: List[Result[Int, Text]]) -> Int:
    for (i, item) in enumerate(data).iter():
        ignore item
        break
    return 0
''', b"E_MUST_USE")

    source.write_text((Path(__file__).parent / "fixtures" / "collect.lsyn").read_text())
    execute(source, b"")
    # Exercise every octet, including the UTF-8 invalid range, in wire order.
    payload = "".join(f"\\x{byte:02x}" for byte in range(256))
    source.write_text('''@entry
function main():
    val raw = b"PAYLOAD"
    match raw.to_array(256):
        case Some(items):
            assert items.to_bytes() == raw
            assert items.to_bytes(0) == b""
            assert items.to_bytes(256) == raw
            assert items.to_bytes(129) == raw[:129]
            for i in range(256):
                assert (items[i] as Int) == i
        case None:
            assert false
'''.replace("PAYLOAD", payload))
    execute(source, b"")
    reject("""function bad(items: List[Result[Int, Text]]):
    ignore items.to_array(2)
""", b"E_MUST_USE")
    reject("""function bad(items: Array[Int, 2]):
    ignore items.to_bytes()
""", b"E_NAME")
    reject("""function bad(items: Array[UInt[8], 2]):
    ignore items.to_bytes(1, 2)
""", b"E_ARGUMENT")
    reject("""function bad(items: Array[UInt[8], 2], n: Int):
    ignore items.to_bytes(n)
""", b"E_TYPE")
    for count in (3, 18446744073709551615):
        source.write_text(f"""val data = array.fill(0 as UInt[8], 2)
ignore data.to_bytes({count})
""")
        execute(source, b"", b"E_INDEX")
    source.write_text("""var block = array.fill(65 as UInt[8], 5000)
val prefix = block.to_bytes(3)
block[0] = 90
assert prefix == b"AAA"
assert block.to_bytes(1) == b"Z"
""")
    execute(source, b"", flags=("--blob-live-bytes", "12"))
    reject("""function bad(data: Bytes, n: Int):
    ignore data.to_array(n)
""", b"E_TYPE")
    for arg, code in (("n", b"E_TYPE"), ("-1", b"E_ARGUMENT"), ("true", b"E_TYPE"),
                      ("", b"E_INFER"), ("1, 2", b"E_ARGUMENT"), ("999999999999", b"E_LIMIT")):
        reject(f"""function bad(items: List[Int], n: Int):
    ignore items.to_array({arg})
""", code)
    reject("""from std import list
function bad(items: List[Result[Int, Text]]) -> List[Result[Int, Text]]:
    return list.collect_up_to(items, 1)
""", b"E_MUST_USE")
    reject("""from std import list
function bad():
    ignore list.collect_up_to(range(5), -1)
""", b"E_LITERAL")
    reject("""from std import list
function bad():
    ignore list.collect(42)
""", b"Iterable[C]")

    # A concrete Iterator item can give context to a list or array
    # literal even when the source itself is a separate generic slot.
    source.write_text("""\
from std import iter, list
function first_or[S: Iterable[C], C: Iterator[T], T](xs: S, default_value: T) -> T:
    for x in xs:
        return x
    return default_value
function sum_lengths[S: Iterable[C], C: Iterator[Text]](xs: S) -> UInt[64]:
    var n: UInt[64] = 0
    for x in xs:
        n += x.byte_length()
    return n
val byte: UInt[8] = 2
assert iter.contains([1, 2], byte)
assert not iter.contains([], byte)
assert iter.index_of(Array(), byte) == None
assert iter.index_of(Array(1, 2), byte) == Some(1)
assert first_or([], byte) == byte
assert first_or([1], byte) == 1
assert first_or(default_value = byte, xs = Array(1, 2)) == 1
assert sum_lengths([]) == 0
assert sum_lengths(Array()) == 0
val xs: List[Text] = list.collect([])
assert xs.is_empty()
assert not iter.contains([None], Some(1))
assert iter.index_of([[], [2]], [byte]) == Some(1)
assert first_or(Array(), (byte, "x")) == (byte, "x")
assert first_or([([], 1)], ([true], byte)) == ([], 1)
""")
    execute(source, b"")

    # The key comes from another argument, the value from the rows.
    source.write_text("""\
function second[S: Iterable[C], C: Iterator[(A,B)], A, B](xs: S, key: A) -> Option[B]:
    for (a, b) in xs:
        if a == key:
            return Some(b)
    return None
val byte: UInt[8] = 2
val name = second([(1, "X"), (2, "Y")], byte)
assert name == Some("Y")
val found = second([([], "X")], [true])
assert found == None
function lookup[S: Iterable[C], C: Iterator[record(key: A, value: B)], A, B](xs: S, key: A) -> Option[B]:
    for row in xs:
        if row.key == key:
            return Some(row.value)
    return None
val named = lookup([record(value = [], key = 1), record(key = 2, value = ["Y"])], byte)
assert named == Some(["Y"])
val names = second(key = byte, xs = Array((2, []), (1, ["X"])))
assert names == Some([])
val same = second([([], true)], List::[Text]())
assert same == Some(true)
function nested[S: Iterable[C], C: Iterator[List[(A, B)]], A, B](xs: S, key: A) -> Option[B]:
    for row in xs:
        for (k, v) in row:
            if k == key:
                return Some(v)
    return None
val item = nested([[(2, "X")]], byte)
assert item == Some("X")
""")
    execute(source, b"")

    # Element-by-element skipping cannot fit in this instruction budget.
    # Include the partially consumed cursor, where position + max would wrap.
    source.write_text("""\
from std import iter, list
function skip_test():
    val max: UInt[64] = 18446744073709551615
    var bytes = b"abcdefghijklmnopqrstuvwxyz012345"
    var items = [1, 2, 3, 4]
    for i in range(15):
        bytes = bytes + bytes
        items = items + items
    assert iter.nth(bytes, 1048575) == Some(53)
    assert iter.nth(items, 131071) == Some(4)
    assert list.collect(iter.skip(bytes, 1048574)) == [52, 53]
    assert list.collect(iter.skip(items, 131070)) == [3, 4]
    assert list.collect(iter.skip(items, 131072)).is_empty()
    assert list.collect(iter.skip(bytes, 1048577)).is_empty()
    match items.iter().next():
        case Some((1, rest)):
            assert list.collect(iter.skip(rest, 131069)) == [3, 4]
            assert list.collect(iter.skip(rest, max)).is_empty()
            assert list.collect_up_to(rest, 2) == [2, 3]
        case _:
            assert false
    val array = array.fill(7, 8192)
    assert list.collect(iter.skip(array, 8191)) == [7]
skip_test()
""")
    execute(source, b"", flags=("--steps", "5000"))
    source.write_text("""\
from std import iter, list
const LAST = list.collect(iter.skip(range(1000000000), 999999998))
function check_ranges(max: UInt[64]):
    assert iter.nth(range(1000000000), 999999999) == Some(999999999)
    assert LAST == [999999998, 999999999]
    assert list.collect(iter.skip(range(1000000000), 999999998)) == LAST
    val negative: Int = -3
    assert list.collect(iter.skip(range(3000000001, -3, negative), 1000000000)) == [1, -2]
    assert list.collect(iter.skip(range(0, 100000000000000000000, 5), max) |> iter.limit(it, 1)) == [92233720368547758075]
    val high: UInt[8] = 255
    val low: UInt[8] = 0
    val stride: Int[8] = -128
    assert list.collect(iter.skip(range(high, low, stride), 1)) == [127]
    assert list.collect(iter.skip(range(high, low, stride), max)).is_empty()
    assert list.collect(iter.skip(range(high, low, negative), 84)) == [3]
    assert list.collect(iter.skip(range(low, high, negative), 1)).is_empty()
    val start: Int[64] = -9223372036854775808
    val stop: Int[64] = 9223372036854775807
    assert list.collect(iter.skip(range(start, stop), max - 1)) == [9223372036854775806]
    assert list.collect(iter.skip(range(start, stop), max)).is_empty()
    match range(0, 20, 3).next():
        case Some((0, tail)):
            assert list.collect(iter.skip(tail, 4)) == [15, 18]
        case _:
            assert false
check_ranges(18446744073709551615)
""")
    execute(source, b"", flags=("--steps", "2000"))
    # Skipping a mapped element must still invoke its callback.
    source.write_text("""\
from std import iter, list
function guarded(n: Int) -> Int:
    assert n != 2, "skipped callback"
    return n
ignore list.collect(iter.skip(iter.map([1, 2, 3], guarded), 2))
""")
    execute(source, b"", b"skipped callback")

    execute(Path(__file__).parent / "fixtures" / "lazy_rolling.lsyn", b"", flags=("--list-elements", "64"))
    source.write_text("""from std import iter
for total in iter.rolling_sum(range(500), 256):
    assert total >= 0
""")
    execute(source, b"", b"E_LIMIT", flags=("--list-live-bytes", "4096"))
    execute(source, b"", b"E_LIMIT", flags=("--list-elements", "63"))

    source.write_text("""from std import iter
for low in iter.rolling_min(range(500), 256):
    assert low >= 0
""")
    execute(source, b"", b"E_LIMIT", flags=("--list-live-bytes", "4096"))
    execute(source, b"", b"E_LIMIT", flags=("--list-elements", "63"))
    reject("""from std import iter
ignore iter.rolling_max(range(6), -1)
""", b"E_LITERAL")

    reject("""from std import iter
ignore iter.merge_all([1, 2])
""", b"E_INTERFACE")
    source.write_text("""from std import iter, list
val streams = iter.map(range(6), i => range(i, 10))
ignore list.collect_up_to(iter.merge_all(streams), 1)
""")
    execute(source, b"", b"E_LIMIT", flags=("--list-elements", "5"))

    execute(Path(__file__).parent / "fixtures" / "merge_pages.lsyn", b"", flags=("--list-elements", "65"))
    source.write_text("""from std import iter, list
val streams = iter.map(range(65), i => range(i, 100))
assert list.collect_up_to(iter.merge_all(streams), 1) == [0]
""")
    execute(source, b"", b"E_LIMIT", flags=("--list-elements", "64"))
    execute(source, b"", b"E_LIMIT", flags=("--list-live-bytes", "4096"))

    execute(Path(__file__).parent / "fixtures" / "merge.lsyn", b"", flags=("--list-elements", "16"))
    reject("""from std import iter
ignore iter.merge(range(5), ["a"])
""", b"E_INTERFACE")
    reject("""from std import iter
function bad(items: List[Result[Int, Text]]):
    ignore iter.merge_with(items, items, (a, b) => false)
""", b"E_MUST_USE")

    execute(Path(__file__).parent / "fixtures" / "top.lsyn", b"", flags=("--list-elements", "16"))
    source.write_text("""from std import list
ignore list.top(range(6), 6)
""")
    execute(source, b"", b"E_LIMIT", flags=("--list-elements", "5"))
    reject("""from std import list
ignore list.top(range(6), -1)
""", b"E_LITERAL")
    reject("""from std import list
function bad(items: List[Result[Int, Text]]):
    ignore list.top_by(items, 2, x => 0)
""", b"E_MUST_USE")

    execute(Path(__file__).parent / "fixtures" / "rolling_extrema.lsyn", b"", flags=("--list-elements", "32"))
    for size in (1, 6):
        source.write_text(f"""from std import list
ignore list.rolling_min(range(6), {size})
""")
        execute(source, b"", b"E_LIMIT", flags=("--list-elements", "5"))
    reject("""from std import list
ignore list.rolling_max(range(6), -1)
""", b"E_LITERAL")

    execute(Path(__file__).parent / "fixtures" / "rolling.lsyn", b"", flags=("--list-elements", "16"))
    for size in (1, 6):
        source.write_text(f"""from std import list
ignore list.rolling_sum(range(6), {size})
""")
        execute(source, b"", b"E_LIMIT", flags=("--list-elements", "5"))
    reject("""from std import list
ignore list.rolling_sum(range(6), -1)
""", b"E_LITERAL")

    execute(Path(__file__).parent / "fixtures" / "windows.lsyn", b"", flags=("--list-elements", "5"))
    for expr in ("iter.pairwise(items)", "iter.windows(items, 2)"):
        reject(f"""from std import iter, list
function bad(items: List[Result[Int, Text]]):
    ignore list.collect({expr})
""", b"E_MUST_USE")
    source.write_text("""from std import iter
for window in iter.windows(range(6), 6):
    assert window.length() == 6
""")
    execute(source, b"", b"E_LIMIT", flags=("--list-elements", "5"))

    execute(Path(__file__).parent / "fixtures" / "chunks.lsyn", b"", flags=("--list-elements", "5"))
    source.write_text("""from std import iter
for batch in iter.chunks(range(6), 6):
    assert batch.length() == 6
""")
    execute(source, b"", b"E_LIMIT", flags=("--list-elements", "5"))
    reject("""from std import iter
ignore iter.chunks(range(3), -1)
""", b"E_LITERAL")

    execute(Path(__file__).parent / "fixtures" / "flatten.lsyn", b"", flags=("--list-elements", "8"))
    reject("""from std import iter
ignore iter.flatten([1, 2])
""", b"E_INTERFACE")
    reject("""from std import iter
ignore iter.flat_map([1, 2], n => n + 1)
""", b"E_INTERFACE")

    source.write_text((Path(__file__).parent / "fixtures" / "lazy_iter.lsyn").read_text())
    execute(source, b"")
    source.write_text("""from std import iter
function step(a: Int, n: Int) -> Result[Int, Text]:
    assert n <= 3
    if n == 3:
        return Err("end")
    return Ok(a + n)
var count = 0
for item in iter.try_scan(range(1000000000), 0, step):
    if count == 3:
        assert item == Err("end")
    else:
        assert item == Ok(count * (count + 1) // 2)
    count += 1
assert count == 4
""")
    execute(source, b"", flags=("--list-elements", "1"))
    # A lazy map creates only the requested results. An eager list would
    # discard already-created errors from the tail on the first failure.
    parse_steps = """from std import iter, numbers, result
function combine(a: Int, x: Result[Int, numbers.IntParseError]) -> Result[Int, numbers.IntParseError]:
    return Ok(a + x?)
val inputs = iter.map(["2", "x", "y"], numbers.parse_int)
val (ok, errors) = result.partition(iter.try_scan(inputs, 10, combine))
assert ok == [12] and errors == [numbers.IntParseError.InvalidSyntax]
"""
    source.write_text(parse_steps)
    execute(source, b"")
    eager = parse_steps.replace("iter.map(", "list.map(").replace("import iter,", "import iter, list,")
    error = reject(eager, b"E_MUST_USE")
    assert b"iter.try_scan" in error.splitlines()[0] and b"iter.map" in error.splitlines()[0], error
    assert error.splitlines()[1].endswith(b"bad.lsyn:5:20"), error
    assert b"<std.iter>:" in error and b"iterator requested here: <std.result>:" in error, error
    # Keep one checker alive while the user moves the demand. Cached standard
    # functions must not point at the previous source position.
    path = root / "bad.lsyn"
    with subprocess.Popen([cli, "check", "--session", path], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as session:
        try:
            assert session.stdout.readline() == error.splitlines(keepends=True)[0]
            assert session.stdout.readline().endswith(b"bad.lsyn:5:20\n")
            path.write_text("\n\n" + eager)
            output, _ = session.communicate(b"\n:quit\n", timeout=15)
            assert b"bad.lsyn:7:20\n" in output and b"bad.lsyn:5:20\n" not in output, output
        finally:
            session.kill()
    reject("""from std import iter
function add(total: Int, n: Int) -> Result[Int, Text]:
    return Ok(total + n)
for step in iter.try_scan([3, 2, 1], 0, add):
    pass
""", b"E_MUST_USE")
    reject("from std import iter\nignore iter.try_scan([1], 0, (a, n) => a + n)\n", b"E_TYPE")
    reject("""from std import iter
function noisy(total: Int, n: Int) -> Result[Int, Text]:
    ignore stdout.write_line(f"{n}")
    return Ok(total + n)
ignore iter.try_scan(range(2), 0, noisy)
""", b"E_EFFECT")
    reject("""from std import iter
ignore iter.contains(b"abc", 256)
""", b"E_LITERAL")
    reject("""from std import list
ignore list.index_of([1], true)
""", b"E_TYPE")
    reject("""from std import list
function identity(x: Int) -> Int:
    effects []
    return x
ignore list.contains([identity], identity)
""", b"do not define equality")
    reject("""from std import iter, list
function bad(paths: List[Text]):
    ignore list.collect(iter.map(paths, path => files.read_text(path)))
""", b"E_EFFECT")
    reject("""from std import iter, list
function bad(items: List[Result[Int, Text]]):
    ignore list.collect(iter.limit(items, 1))
""", b"E_MUST_USE")
    reject("""from std import iter
function bad():
    ignore iter.filter(range(3), n => n + 1)
""", b"E_TYPE")
    reject("from std import iter\nignore iter.nth(range(3), -1)\n", b"E_LITERAL")
    reject("from std import iter\nignore iter.nth(42, 1)\n", b"Iterable[C]")
    error = reject("""from std import iter
val data: List[Result[Int, Text]] = [Err("bad"), Ok(1)]
ignore iter.nth(data, 1)
""", b"E_MUST_USE")
    assert error.splitlines()[1].endswith(b"bad.lsyn:3:8"), error
    assert b"early exit may discard" in error and b"<std.iter>:" in error, error
    reject("from std import iter\nignore iter.skip(range(3), -1)\n", b"E_LITERAL")
    reject("from std import iter\nignore iter.skip(42, 1)\n", b"Iterable[C]")
    reject("""from std import iter, result
val data: List[Result[Int, Text]] = [Err("bad"), Ok(1)]
val (good, bad) = result.partition(iter.skip(data, 1))
""", b"E_MUST_USE")
    reject("""from std import iter
function bad():
    ignore iter.limit(range(3), -1)
""", b"E_LITERAL")
    reject("""from std import iter
function combine(a: Int, b: Int) -> Result[Int, Bool]:
    return Ok(a + b)
function bad():
    iter.try_fold(range(4), 0, combine)
""", b"E_MUST_USE")
    reject('from std import iter\nignore iter.scan([1], 0, (a, n) => "wrong")\n', b"E_TYPE")
    # Even partitioning every output cannot handle a seed lost on empty input.
    error = reject("""from std import iter, result
val seed: Result[Int, Text] = Err("initial")
val (values, errors) = result.partition(iter.scan(range(0), seed, (a, n) => a))
""", b"E_MUST_USE")
    assert b"initial Result" in error.splitlines()[0] and error.splitlines()[1].endswith(b"bad.lsyn:3:24"), error
    reject("""from std import iter
function noisy(total: Int, n: Int) -> Int:
    ignore stdout.write_line(f"{n}")
    return total + n
ignore iter.scan(range(2), 0, noisy)
""", b"E_EFFECT")
    reject("""from std import iter
function bad():
    ignore iter.fold(range(3), 0, (a, n) => "wrong")
""", b"E_TYPE")
    reject("""from std import iter
function noisy(n: Int) -> Bool:
    ignore stdout.write_line(f"{n}")
    return true
function bad():
    ignore iter.any(range(2), noisy)
""", b"E_EFFECT")
    reject('from std import iter\nignore iter.chain([1], ["x"])\n', b"E_TYPE")
    reject("from std import iter\nignore iter.chain(1, [1])\n", b"Iterable[C]")
    reject("from std import iter\nignore iter.chain([1], 42)\n", b"Iterable[D]")
    reject("""from std import iter
function bad(items: List[Result[Int, Text]]):
    val chain = iter.chain([Ok(1)], items)
""", b"E_MUST_USE")
    reject("""from std import iter
function bad():
    ignore iter.zip(range(1), 42)
""", b"Iterable[D]")
    reject("""from std import iter, list
function bad(items: List[Result[Int, Text]]):
    ignore list.collect(iter.zip(range(1), items))
""", b"E_MUST_USE")
    # Detect the final left read even when the right side ends after one item.
    source.write_text("""from std import iter, list
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val max: UInt[64] = 18446744073709551615
    val left = enumerate("xx", max)
    ignore list.collect(iter.zip(left, range(1)))
    return Ok(ExitStatus(0))
""")
    execute(source, b"", b"E_OVERFLOW")

    # These lambdas know their inputs before their results. None exits
    # only the current invocation, including nested and captured callbacks.
    source.write_text("""\
from std import iter, list
val xs: List[Option[Int]] = [Some(1), None, Some(3)]
val ys = iter.filter_map(xs, x => Some(x? + 1))
assert list.collect(ys) == [2, 4]
val mapped = list.map(xs, x => Some(f"item {x?}"))
assert mapped == [Some("item 1"), None, Some("item 3")]
val offset = 4
val shifted = iter.filter_map(xs, x => Some(x? + offset))
assert list.collect(shifted) == [5, 7]
function positive(n: Int) -> Option[Text]:
    if n > 1:
        return Some(f"n={n}")
    return None
assert list.collect(iter.filter_map(xs, x => positive(x?))) == ["n=3"]
val layer = list.map(xs, x => list.map(xs, y => Some(x? + y?)))
assert layer == [[Some(2), None, Some(4)], [None, None, None], [Some(4), None, Some(6)]]
val one = Some(42) |> (x => Some(x? + 1))
assert one == Some(43)
val two = xs.get(1) |> (x => Some((x?)? + 1))
assert two == None
function unpack(x: Option[Int]) -> Result[Option[Int], Text]:
    val r = x |> (n => Some(n? + 2))
    return Ok(r)
assert unpack(None) == Ok(None)
assert unpack(Some(2)) == Ok(Some(4))
const KEPT = [Some(1), None, Some(3)] |> iter.filter_map(it, x => Some(x? + 1)) |> list.collect
assert KEPT == [2, 4]
function apply[T, U](x: T, f: (T) -> U effects []) -> U:
    return f(x)
val from_pipe = apply(xs.get(0), x => Some((x?)? + 4))
assert from_pipe == Some(5)
val absent = apply(xs.get(1), x => Some((x?)? + 4))
assert absent == None
val piped = iter.filter_map(xs, x => Some(x? |> (i => Some(i + 1))?))
assert list.collect(piped) == [2, 4]
""")
    execute(source, b"")

    # Neither adapter should build a list of the matching prefix.
    source.write_text("""\
from std import iter
function bounded():
    val values = range(0 as UInt[64], 20000)
    val rest = values |> iter.skip_while(it, n => n < 10000)
    assert iter.nth(rest, 1) == Some(10001)
    val prefix = values |> iter.take_while(it, n => n < 10000)
    assert iter.nth(prefix, 9999) == Some(9999)
bounded()
""")
    execute(source, b"", flags=("--list-elements", "1"))

    for operation in ("span", "take_while", "skip_while"):
        reject(f"from std import iter\nignore iter.{operation}(range(3), n => n + 1)\n", b"E_TYPE")
        reject(f"from std import iter\nignore iter.{operation}(42, n => true)\n", b"Iterable[C]")
        reject(f"""from std import iter
function noisy(n: Int) -> Bool:
    ignore stdout.write_line(f"{{n}}")
    return true
ignore iter.{operation}(range(3), noisy)
""", b"E_EFFECT")

    # The first outer Some is final, even for Some(None) or Some(Err).
    source.write_text("""\
from std import iter, numbers, text
val fields = text.split("no,42,99", ",")
val first = iter.find_map(fields, s => numbers.parse_int(s).ok())
assert first == Some(42)
val xs: List[Option[Int]] = [None, Some(3), Some(4)]
val offset = 2
assert iter.find_map(xs, x => Some(x? + offset)) == Some(5)
assert iter.find_map(xs, x => Some(x)) == Some(None)
const FIRST = [None, Some(4), Some(5)] |> iter.find_map(it, x => Some(x? + 1))
assert FIRST == Some(5)
match iter.find_map(["bad","1"], s => Some(numbers.parse_int(s))):
    case Some(Err(numbers.IntParseError.InvalidSyntax)):
        pass
    case _:
        assert false
""")
    execute(source, b"")
    reject("""from std import iter
function noisy(n: Int) -> Option[Int]:
    ignore stdout.write_line(f"{n}")
    return Some(n)
val x = iter.find_map(range(3), noisy)
""", b"E_EFFECT")
    reject("""from std import iter, numbers
val parsed = iter.find_map(["1"], x => Some(numbers.parse_int(x)))
""", b"E_MUST_USE")
    reject("from std import iter\nval x = iter.find_map(range(3), n => n + 1)\n", b"E_TYPE")

    # Eager filter_map accepts any finite iterable and unwraps one layer.
    source.write_text("""\
from std import iter, list, numbers, result, text
function positive(n: Int) -> Option[Text]:
    if n > 1:
        return Some(f"n={n}")
    return None
assert list.filter_map([], positive).is_empty()
assert list.filter_map([1, 0, -1], positive).is_empty()
assert list.filter_map(Array(2, 0, 3, 2), positive) == ["n=2", "n=3", "n=2"]
assert list.filter_map(range(4), positive) == ["n=2", "n=3"]
val xs: List[Option[Int]] = [Some(1), None, Some(3)]
val offset = 4
assert list.filter_map(xs, x => Some(x? + offset)) == [5, 7]
assert list.filter_map(xs, x => Some(x)) == xs
const KEPT = [Some(1), None, Some(3)] |> list.filter_map(it, x => Some(x? + 1))
assert KEPT == [2, 4]
val fields = text.split("1,x,2,1", ",")
assert list.filter_map(fields, x => numbers.parse_int(x).ok()) == [1, 2, 1]
val parsed = list.filter_map(fields, x => Some(numbers.parse_int(x)))
val (values, errors) = result.partition(parsed)
assert values == [1, 2, 1]
assert errors == [numbers.IntParseError.InvalidSyntax]
val saved = list.filter_map::[Int, Text]
assert saved([2], positive) == ["n=2"]
assert saved(range(4), positive) == ["n=2", "n=3"]
val source = iter.map(range(6), x => x - 1)
assert list.filter_map(transform = positive, values = source) == list.collect(iter.filter_map(source, positive))
""")
    execute(source, b"")
    reject("from std import list\nval xs = list.filter_map([1], x => x + 1)\n", b"E_TYPE")
    reject('from std import list, numbers\nval xs = list.filter_map(["1"], x => Some(numbers.parse_int(x)))\n',
           b"E_MUST_USE")

    # Partition handles each outer Result and preserves both lists in
    # source order. A Result inside either payload still needs handling.
    source.write_text("""\
from std import iter, numbers, text, result
val left: List[Result[Int, Text]] = [Ok(1), Err("a")]
val right: List[Result[Int, Text]] = [Err("b"), Ok(2)]
val (good, bad) = result.partition(iter.chain(left, right))
assert good == [1, 2]
assert bad == ["a", "b"]
val ready: List[Result[Int, Text]] = [Ok(2), Err("bad"), Ok(1), Err("last")]
val (values, errors) = result.partition(ready)
assert values == [2, 1]
assert errors == ["bad", "last"]
assert result.partition([Ok(2), Err("a"), Ok(3)]) == ([2,3], ["a"])
val empty: (List[Int], List[Text]) = result.partition([])
assert empty == ([], [])
val parsed = text.split("1,x,2", ",") |> iter.map(it, numbers.parse_int) |> result.partition
assert parsed == ([1, 2], [numbers.IntParseError.InvalidSyntax])
val array = result.partition(Array(Err("fail"), Ok(1), Err("fail")))
assert array == ([1], ["fail", "fail"])
val bytes: (List[UInt[8]], List[Text]) = result.partition([Ok(2), Ok(1)])
assert bytes == ([2,1], [])
val nested: List[Result[Result[Int, Text], Bool]] = [Ok(Ok(7)), Err(false), Ok(Err("inner"))]
val (more,flags) = result.partition(nested)
assert flags == [false]
assert result.partition(more) == ([7],["inner"])
const GROUPS = result.partition([Ok(2), Err("bad"), Ok(1), Err("bad")])
assert GROUPS == ([2,1], ["bad", "bad"])
val failed: (List[Int], List[Text]) = result.partition([Err("a"), Err("b")])
assert failed == ([], ["a","b"])
val recursive: List[Result[Text, Result[Int, Text]]] = [Err(Ok(7)), Ok("done"), Err(Err("inner"))]
val (words, reasons) = result.partition(recursive)
assert words == ["done"]
assert result.partition(reasons) == ([7],["inner"])
assert result.partition([Ok(5), Err(5), Err(1), Ok(5)]) == ([5,5],[5,1])
const NUMBERED = result.partition_indexed([Ok(2), Err("bad"), Ok(1), Err("bad")])
assert NUMBERED == ([(0, 2), (2, 1)], [(1, "bad"), (3, "bad")])
val empty_indexed: (List[(UInt[64], Int)], List[(UInt[64], Text)]) = result.partition_indexed([])
assert empty_indexed == ([], [])
val array_indexed = result.partition_indexed(Array(Err("fail"), Ok(1), Err("fail")), start = 1)
assert array_indexed == ([(2, 1)], [(1, "fail"), (3, "fail")])
val max: UInt[64] = 18446744073709551615
val single: List[Result[Int, Text]] = [Err("last")]
val (no_items, final_errors) = result.partition_indexed(single, max)
assert no_items.is_empty() and final_errors == [(max, "last")]
val checked = text.split("1,x,2", ",") |> iter.map(it, numbers.parse_int) |> result.partition_indexed
assert checked == ([(0, 1), (2, 2)], [(1, numbers.IntParseError.InvalidSyntax)])
function split(n: Int) -> Result[Int, Int]:
    if n % 2 == 0:
        return Ok(n)
    return Err(n)
val cursor = iter.map(range(6), split).iter()
match cursor.next():
    case Some((head, rest)):
        assert head == Ok(0)
        assert result.partition(rest) == ([2,4],[1,3,5])
        assert result.partition_indexed(rest, 1) == ([(2,2),(4,4)], [(1,1),(3,3),(5,5)])
    case None:
        assert false
""")
    execute(source, b"")
    reject("""\
from std import result
val xs: List[Result[Result[Int, Text], Bool]] = [Ok(Ok(1))]
val (pending, errors) = result.partition(xs)
assert errors == []
""", b"E_MUST_USE")
    reject("""from std import result
val xs: List[Result[Int, Result[Int, Text]]] = [Err(Ok(1))]
val (values, pending) = result.partition(xs)
assert values == []
""", b"E_MUST_USE")
    reject("""from std import result
val groups = result.partition([1, 2])
""", b"E_INTERFACE")

    # The maximum index is legal until a second item is actually produced.
    source.write_text("""from std import result
val max: UInt[64] = 18446744073709551615
val both = result.partition_indexed([Ok(2), Err("bad")], max)
""")
    execute(source, b"", b"E_OVERFLOW")
    reject('from std import result\nignore result.partition_indexed([Ok(2), Err("x")], -1)\n', b"E_LITERAL")
    reject("from std import result\nignore result.partition_indexed([1, 2])\n", b"E_INTERFACE")
    for item_type, item, unused in (("Result[Result[Int, Text], Bool]", "Ok(Ok(1))", "errors"),
                                    ("Result[Int, Result[Int, Text]]", "Err(Ok(1))", "values")):
        reject(f"""from std import result
val xs: List[{item_type}] = [{item}]
val (values, errors) = result.partition_indexed(xs)
assert {unused}.is_empty()
""", b"E_MUST_USE")

    # try_map pulls just enough input. Both the lazy source and the
    # transform guard against an extra call after the first failure.
    source.write_text("""\
from std import iter, numbers, list, text
function parse(field: Text) -> Result[Int, numbers.IntParseError]:
    assert field != "unreachable"
    return numbers.parse_int(field)
function guard(field: Text) -> Text:
    assert field != "unreachable"
    return text.trim(field)
function positive(n: Int) -> Result[Int, Text]:
    if n <= 0:
        return Err("not positive")
    return Ok(n)
function small(n: Int) -> Result[Int, Int]:
    if n >= 3:
        return Err(n)
    return Ok(n)
const READINGS = list.try_map(text.split("1,2,3", ","), numbers.parse_int)
assert READINGS == Ok([1, 2, 3])
assert list.try_map(text.split("1,x,unreachable", ","), parse) == Err(numbers.IntParseError.InvalidSyntax)
val fields = text.split(" 3 , x ,unreachable", ",") |> iter.map(it, guard)
assert list.try_map(fields, parse) == Err(numbers.IntParseError.InvalidSyntax)
assert list.try_map(range(1000000000), small) == Err(3)
assert list.try_map(Array("1", "2"), numbers.parse_int) == Ok([1, 2])
assert list.try_map(range(0), small) == Ok([])
assert list.try_map([], numbers.parse_int) == Ok([])
assert list.try_map::[Text, Int, numbers.IntParseError](["2"], numbers.parse_int) == Ok([2])
assert list.try_map(transform = parse, values = text.lines("1\\n2")) == Ok([1, 2])
val saved = list.try_map::[Text, Int, numbers.IntParseError]
assert saved(["2"], numbers.parse_int) == Ok([2])
assert saved(text.split("2,3", ","), numbers.parse_int) == Ok([2,3])
val typed: (List[Text], (Text) -> Result[Int, numbers.IntParseError] effects []) -> Result[List[Int], numbers.IntParseError] effects [] = list.try_map
assert typed(["2"], numbers.parse_int) == Ok([2])
match list.try_map(text.split("2,0,x", ","), s => positive(numbers.parse_int(s)?)):
    case Err(Text(reason)):
        assert reason == "not positive"
    case _:
        assert false
function byte(n: UInt[8]) -> Result[UInt[8], Bool]:
    return Ok(n)
assert list.try_map([1, 2], byte) == Ok([1, 2])
assert list.try_map(Array(1, 2), byte) == Ok([1, 2])
assert list.try_map(Array(), byte) == Ok([])
function check(n: Int) -> Result[Int, Text]:
    if n < 0:
        return Err("negative")
    return Ok(n)
val success = iter.map(range(4), check)
assert list.try_map(success, item => item) == Ok([0, 1, 2, 3])
""")
    execute(source, b"")
    ready = """from std import list
function add(total: Int, x: Result[Int, Text]) -> Result[Int, Text]:
    return Ok(total + x?)
val ready: List[Result[Int, Text]] = [Ok(2),Err("lost")]
"""
    for fn, args in (("try_map", "item => item"), ("try_fold", "0, add"),
                     ("find", "item => item.is_ok()"), ("any", "item => item.is_ok()"),
                     ("all", "item => item.is_ok()"), ("collect_up_to", "1")):
        error = reject(ready + f"ignore list.{fn}(ready, {args})\n", b"E_MUST_USE")
        title, location = error.splitlines()[:2]
        assert f"list.{fn} ".encode() in title and b"std.result.partition" in title, error
        assert location.endswith(b"bad.lsyn:5:8") and b"<std.list>:" in error, error
    # Neither a wrapped input nor the successful outputs of a fallible map
    # can be passed directly to result.partition to fix this loss.
    error = reject("""from std import list
val ready: List[Option[Result[Int, Text]]] = [Some(Ok(3)), Some(Err("late"))]
ignore list.collect_up_to(ready, 1)
""", b"E_MUST_USE")
    assert b"std.result.partition" not in error and b"each input" in error.splitlines()[0], error
    error = reject("""from std import list
function wrap(x: Int) -> Result[Result[Int, Text], Text]:
    return Ok(Ok(x))
ignore list.try_map(range(3), wrap)
""", b"E_MUST_USE")
    assert b"earlier outputs" in error.splitlines()[0] and b"std.result.partition" not in error, error
    assert error.splitlines()[1].endswith(b"bad.lsyn:4:8"), error
    reject("""\
from std import list
function log(n: Int) -> Result[Int, Text]:
    ignore console.write_line(f"{n}")
    return Ok(n)
ignore list.try_map(range(3), log)
""", b"E_EFFECT")
    reject("""from std import list, numbers, text
val lost = list.try_map(text.split("x", ","), numbers.parse_int)
""", b"E_MUST_USE")

    # Skip exactly one layer of None. Demand stops before the guarded item.
    source.write_text("""from std import iter, list
function skip(n: Int) -> Option[Int]:
    if n % 2 == 0:
        return None
    return Some(n * 10)
function guarded(n: Int) -> Option[Int]:
    assert n < 4
    return skip(n)
const KEEP = range(5) |> iter.filter_map(it, skip) |> list.collect
assert KEEP == [10, 30]
val stream = iter.filter_map(range(6), skip)
assert list.collect(stream) == [10, 30, 50]
assert list.collect(stream) == [10, 30, 50]
assert list.collect(iter.filter_map(range(3), n => Some(n))) == [0, 1, 2]
assert list.collect(iter.filter_map(range(0), skip)).is_empty()
assert list.collect(iter.filter_map(range(1), skip)).is_empty()
assert list.collect(iter.limit(iter.filter_map(range(10000), guarded), 2)) == [10, 30]
match stream.iter().next():
    case Some((head, rest)):
        assert head == 10
        assert list.collect(rest) == [30, 50]
    case None:
        assert false
function nest(n: Int) -> Option[Option[Int]]:
    if n == 0:
        return Some(None)
    if n == 1:
        return None
    return Some(Some(n))
val nested: List[Option[Int]] = list.collect(iter.filter_map(range(3), nest))
assert nested == [None, Some(2)]
function last(n: Int) -> Option[Int]:
    if n == 10000:
        return Some(n)
    return None
val bottom = iter.filter_map(range(10001), last)
assert list.collect(bottom) == [10000]
""")
    execute(source, b"")
    reject("""from std import iter
function noisy(n: Int) -> Option[Int]:
    ignore stdout.write_line(f"{n}")
    return Some(n)
function bad():
    ignore iter.filter_map(range(2), noisy)
""", b"E_EFFECT")
    reject("""from std import iter, list
function read(n: Int) -> Option[Result[Int, Text]]:
    return Some(Err("invalid"))
function bad():
    val unused = list.collect(iter.filter_map(range(1), read))
""", b"E_MUST_USE")
