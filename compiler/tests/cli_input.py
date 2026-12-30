"""One consuming protocol for user-defined sources and scoped readers."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, sample = sys.argv[1:]


def execute(path, cases):
    binary = root / path.stem
    subprocess.run([cli, "build", path, binary], check=True, timeout=30)
    for command in ([cli, "start", path], [cli, "start-jit", path], [binary]):
        for stdin, status, out, err in cases:
            p = subprocess.run(command, input=stdin, capture_output=True, timeout=15)
            if (p.returncode, p.stdout, p.stderr) != (status, out, err):
                raise AssertionError((command, stdin, p))


def reject(source, code):
    path = root / "bad.lsyn"
    path.write_text(source)
    p = subprocess.run([cli, "check", path], capture_output=True, timeout=10)
    if p.returncode != 1 or f"error[{code}]".encode() not in p.stderr:
        raise AssertionError((source, code, p))
    return p.stderr


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    execute(Path(sample), [
        (b"", 0, b"Longest line: 0 Unicode scalars\n", b""),
        ("🌳猫\r\nabc\n".encode(), 0, b"Longest line: 3 Unicode scalars\n", b""),
        (b"ok\n\xff\n", 1, b"", b"Cannot read UTF-8 input\n"),
    ])
    program = root / "source.lsyn"
    counter = '''struct Counter:
    var position: Int
    var calls: Int = 0

extend Counter:
    function next(inout self: Self) -> Option[Int]:
        self.calls += 1
        if self.position >= 5:
            return None
        self.position += 1
        return Some(self.position)

'''
    program.write_text('from std import reader\n' + counter + '''
function pull[S: Input[T], T](inout source: S) -> Option[T]:
    return source.next()

function relay[S: Input[T], T](inout source: S) -> Option[T]:
    return pull::[S, T](inout source)

function count[S: Input[T], T](inout source: S) -> UInt[64]:
    var n: UInt[64] = 0
    for value in source:
        ignore value
        n += 1
    return n

@entry
function main() -> ExitStatus:
    var input = Counter(0)
    assert pull(inout input) == Some(1)
    for (i, n) in enumerate(input, start = 2):
        assert (i as Int) == n
        if i == 2:
            continue
        break
    assert input.position == 3
    assert count(inout input) == 2
    assert input.calls == 6
    var second = Counter(0)
    assert reader.fold(inout second, 0, (a, v) => a + v) == 15
    assert second.calls == 6
    with val rows = stdin.lines():
        match relay(inout rows):
            case Some(Ok(line)):
                assert line == "a"
            case None | Some(Err(_)):
                return ExitStatus(1)
        assert count(inout rows) == 2
    return ExitStatus(0)
''')
    execute(program, [(b"a\nb\nc\n", 0, b"", b"")])

    # Scoped streams have a lifetime, unlike reusable iterable values.
    for module, args in (("stdin", ""), ("files", '"data"')):
        for operation in ("lines", "chunks", "text_chunks"):
            call = f"{module}.{operation}({args})"
            for expr in (call, f"result.partition_indexed({call})"):
                line = f"val saved = {expr}"
                error = reject(f"from std import result\n{line}\n", "E_ACCESS")
                example = call.replace('"data"', 'path')
                assert f"for item in {example}:".encode() in error, error
                assert f"with val rows = {example}:".encode() in error and b"inout rows" in error, error
                assert f"bad.lsyn:2:{line.index(operation) + 1}".encode() in error, error
    reject("val saved = stdin.unknown()\n", "E_NAME")
    program.write_text("""struct Local:
    value: Int
extend Local:
    function lines(self: Self) -> Int:
        return self.value
    function chunks(self: Self, size: Int) -> Int:
        return self.value + size

val stdin = Local(5)
val files = Local(7)
assert stdin.lines() == 5
assert files.chunks(2) == 9
""")
    execute(program, [(b"", 0, b"", b"")])

    # None can be a payload or an error as well as end of input.
    program.write_text("""from std import reader
struct InputSource:
    var calls: Int = 0

extend InputSource:
    function next(inout self: Self) -> Option[Result[Option[Int], Option[Text]]]:
        self.calls += 1
        if self.calls == 1:
            return Some(Ok(None))
        if self.calls == 2:
            return Some(Err(None))
        return None

var source = InputSource()
var cursor = reader.lookahead(inout source)
assert cursor.peek(inout source) == Ok(Some(None))
assert cursor.read(inout source) == Ok(Some(None))
assert cursor.peek(inout source) == Err(None)
assert cursor.read(inout source) == Err(None)
assert cursor.peek(inout source) == Ok(None)
assert source.calls == 3
""")
    execute(program, [(b"", 0, b"", b"")])

    for prefix, invocation, name in (
            ("", "reader.find(rows, s => true)", "rows"),
            ("with val items = enumerate(inout rows):\n        ",
             "reader.find_numbered(items, s => true)", "items")):
        code = "from std import reader\nwith val rows = stdin.lines():\n    " + prefix + "ignore " + invocation + "\n"
        error = reject(code, "E_ACCESS")
        assert f"Use 'inout {name}'".encode() in error, error
        program.write_text(code.replace("(" + name + ",", "(inout " + name + ","))
        subprocess.run([cli, "check", program], check=True, timeout=10)

    # Resolve the original std.reader function even when the import was renamed.
    def check_repair(source, corrected, suggestion):
        error = reject(source, "E_INTERFACE")
        assert f"Use '{suggestion}' from std.reader".encode() in error, error
        assert b"$NumberedInput" not in error, error
        program.write_text(corrected)
        subprocess.run([cli, "check", program], check=True, timeout=10)
        return error

    raw = "with val rows = stdin.lines():\n    "
    numbered = raw + "with val items = enumerate(inout rows):\n        "
    for name in ("find", "find_map"):
        callback = "s => Some(s)" if name == "find_map" else "s => true"
        for suffix in ("", "_indexed", "_numbered"):
            plain = suffix == "_numbered"
            owner, prefix = ("rows", raw) if plain else ("items", numbered)
            search = name + suffix
            suggested = name + ("_indexed" if plain else "_numbered")
            for renamed in (False, True):
                head = f"from std.reader import {search} as search" if renamed else "from std import reader"
                call = "search" if renamed else "reader." + search
                start = ", start = 3" if suffix == "_indexed" else ""
                code = f"{head}\n{prefix}ignore {call}(inout {owner}, {callback}{start})\n"
                corrected = code.replace(search, suggested).replace(", start = 3", "")
                error = check_repair(code, corrected, suggested)
                if start:
                    assert b"without a start argument" in error, error
                if plain:
                    assert b"enumerate(inout source)" in error, error

    custom = """from std import reader as r
struct Events:
    pass
extend Events:
    function next(inout self: Self) -> Option[Result[Int, Text]]:
        return None

var events = Events()
ignore r.find_map_numbered(inout events, n => Some(n))
"""
    check_repair(custom, custom.replace("find_map_numbered", "find_map_indexed"), "find_map_indexed")
    # Neither a different element type nor a user-defined namesake warrants a suggestion.
    for source in (custom.replace("Result[Int, Text]", "Int"),
                   custom.replace("Result[Int, Text]", "(Int, Result[Int, Text])").replace("find_map_numbered", "find_map"),
                   """function find[S: Input[Result[T,E]], T, E](inout source: S) -> Bool:
    return false

""" + numbered + "ignore find(inout items)\n"):
        error = reject(source, "E_INTERFACE")
        assert b"from std.reader" not in error, error

    # Continue after each Err in a user input. A native file open error
    # instead produces one Err at the initial position, then EOF.
    program.write_text("""from std import reader
struct Events:
    var calls: Int = 0

extend Events:
    function next(inout self: Self) -> Option[Result[Int, Text]]:
        self.calls += 1
        if self.calls > 4:
            return None
        if self.calls % 2 == 0:
            return Some(Err("late"))
        return Some(Ok(self.calls))

var runs = Events()
var grouped = reader.lookahead(inout runs)
assert grouped.read_run(inout runs, count = 0) == Ok(None)
assert runs.calls == 0
assert grouped.peek(inout runs) == Ok(Some(1))
assert grouped.read_run(inout runs, count = 1) == Ok(Some((1, 1)))
assert runs.calls == 1
assert grouped.peek(inout runs) == Err("late")
assert grouped.read_run(inout runs, count = 0) == Ok(None)
assert grouped.read_run(inout runs) == Err("late")
assert runs.calls == 2
assert grouped.read_run_by(inout runs, n => n > 0) == Err("late")
assert runs.calls == 4
assert grouped.read_run(inout runs) == Ok(None)
assert grouped.read_run(inout runs) == Ok(None)
assert runs.calls == 5
var recover = Events()
var series = reader.lookahead(inout recover)
assert series.read_run(inout recover) == Err("late")
assert recover.calls == 2
assert series.read(inout recover) == Ok(Some(3))
assert recover.calls == 3

var feed = Events()
var cursor = reader.lookahead(inout feed)
assert feed.calls == 0
assert cursor.read_while(inout feed, n => true, count = 0) == Ok([])
assert feed.calls == 0
assert cursor.peek(inout feed) == Ok(Some(1))
assert cursor.peek(inout feed) == Ok(Some(1))
assert cursor.read_while(inout feed, n => n > 1) == Ok([])
assert cursor.read(inout feed) == Ok(Some(1))
assert feed.calls == 1
assert cursor.peek(inout feed) == Err("late")
assert cursor.peek(inout feed) == Err("late")
assert cursor.read(inout feed) == Err("late")
assert feed.calls == 2
assert cursor.read_while(inout feed, n => true, count = 1) == Ok([3])
assert feed.calls == 3
assert cursor.read_while(inout feed, n => true) == Err("late")
assert feed.calls == 4
assert cursor.peek(inout feed) == Ok(None)
assert cursor.read(inout feed) == Ok(None)
assert cursor.read_while(inout feed, n => true) == Ok([])
assert feed.calls == 5

var conditional = Events()
var preview = reader.lookahead(inout conditional)
assert preview.read_if(inout conditional, n => n == 3) == Ok(None)
assert preview.read_if(inout conditional, n => n == 1) == Ok(Some(1))
assert conditional.calls == 1
assert preview.read_if(inout conditional, n => true) == Err("late")
assert preview.read(inout conditional) == Ok(Some(3))
assert conditional.calls == 3

var broken = Events()
var partial_cursor = reader.lookahead(inout broken)
assert partial_cursor.read_while(inout broken, n => true) == Err("late")
assert broken.calls == 2
assert partial_cursor.read(inout broken) == Ok(Some(3))
assert broken.calls == 3

var shared = Events()
with val stream = enumerate(inout shared, start = ~0 - 3):
    assert reader.find_numbered(inout stream, n => n == 1) == Ok(Some((~0 - 3, 1)))
    assert reader.find_map_numbered(inout stream, n => Some(n)) == Err((~0 - 2, "late"))
    assert reader.find_map_numbered(inout stream, n => Some(f"value {n}")) == Ok(Some((~0 - 1, "value 3")))
    assert reader.find_numbered(inout stream, n => true) == Err((~0, "late"))
    assert reader.find_numbered(inout stream, n => true) == Ok(None)
assert shared.calls == 5
var continued = Events()
with val stream = enumerate(inout continued, start = 10):
    assert reader.find_numbered(inout stream, n => n > 1) == Err((11, "late"))
    assert reader.find_numbered(inout stream, n => true) == Ok(Some((12, 3)))
assert continued.calls == 3
assert reader.read(inout continued) == Err("late")

var positions = Events()
assert reader.find_indexed(inout positions, n => n == 1) == Ok(Some((0, 1)))
assert positions.calls == 1
assert reader.find_indexed(inout positions, n => true, start = 10) == Err((10, "late"))
assert positions.calls == 2
assert reader.read(inout positions) == Ok(Some(3))
assert reader.find_indexed(inout positions, n => false, start = ~0) == Err((~0, "late"))
assert positions.calls == 4
assert reader.find_indexed(inout positions, n => true, start = ~0) == Ok(None)
assert positions.calls == 5
var interrupted = Events()
assert reader.find_indexed(inout interrupted, n => n == 3, start = 1) == Err((2, "late"))
assert interrupted.calls == 2
assert reader.find_indexed(inout interrupted, n => n == 3, start = ~0) == Ok(Some((~0, 3)))
assert interrupted.calls == 3

var mapped = Events()
assert reader.find_map_indexed(inout mapped, n => Some(f"value {n}")) == Ok(Some((0, "value 1")))
assert mapped.calls == 1
assert reader.find_map_indexed(inout mapped, n => Some(n), start = 10) == Err((10, "late"))
assert mapped.calls == 2
assert reader.find_map_indexed(inout mapped, n => Some(n * 2), start = ~0) == Ok(Some((~0, 6)))
assert mapped.calls == 3
assert reader.find_map_indexed(inout mapped, n => Some(n), start = ~0) == Err((~0, "late"))
assert mapped.calls == 4
assert reader.find_map_indexed(inout mapped, n => Some(n), start = ~0) == Ok(None)
assert mapped.calls == 5
var skipped = Events()
assert reader.find_map_indexed(inout skipped, n => Some(n).filter(x => x > 2), start = 50) == Err((51, "late"))
assert skipped.calls == 2
assert reader.read(inout skipped) == Ok(Some(3))

var search = Events()
assert reader.find(inout search, n => n == 1) == Ok(Some(1))
assert search.calls == 1
assert reader.find_map(inout search, n => Some(n)) == Err("late")
assert search.calls == 2
assert reader.find_map(inout search, n => Some(f"item {n}")) == Ok(Some("item 3"))
assert search.calls == 3
assert reader.find(inout search, n => n == 3) == Err("late")
assert search.calls == 4
assert reader.find(inout search, n => true) == Ok(None)
assert search.calls == 5
var miss = Events()
assert reader.find(inout miss, n => n == 3) == Err("late")
assert miss.calls == 2
assert reader.read(inout miss) == Ok(Some(3))

var events = Events()
assert reader.read(inout events) == Ok(Some(1))
val parts = reader.partition_indexed(inout events, start = 10)
assert parts == ([(11, 3)], [(10, "late"), (12, "late")])
assert events.calls == 5
val (items, errors) = reader.partition_indexed(inout events)
assert items.is_empty() and errors.is_empty()
assert events.calls == 6

var batches = Events()
val (none, empty) = reader.partition_batch(inout batches, count = 0)
assert none.is_empty() and empty.is_empty() and batches.calls == 0
assert reader.partition_batch(inout batches, 1) == ([(0, 1)], empty)
assert batches.calls == 1
assert reader.partition_batch(inout batches, 2, start = 10) == ([(11, 3)], [(10, "late")])
assert batches.calls == 3
val max: UInt[64] = 18446744073709551615
assert reader.partition_batch(inout batches, 1, max) == (none, [(max, "late")])
assert batches.calls == 4
assert reader.partition_batch(inout batches, max) == (none, empty)
assert batches.calls == 5

var partial = Events()
assert reader.partition_batch(inout partial, 2) == ([(0, 1)], [(1, "late")])
assert partial.calls == 2
val partition: (inout Events, UInt[64]) -> (List[(UInt[64], Int)], List[(UInt[64], Text)]) effects [mutate, io] = reader.partition_indexed::[Events, Int, Text]
assert partition(inout partial, 2) == ([(2, 3)], [(3, "late")])
assert partial.calls == 5

var short = Events()
assert reader.partition_batch(inout short, max) == ([(0, 1), (2, 3)], [(1, "late"), (3, "late")])
assert short.calls == 5

var input_rows = Events()
var disabled = reader.batches(0)
assert disabled.read(inout input_rows).is_none() and input_rows.calls == 0
var pages = reader.batches(3, start = 10)
assert pages.read(inout input_rows) == Some(([(10, 1), (12, 3)], [(11, "late")]))
assert input_rows.calls == 3
assert pages.read(inout input_rows) == Some((none, [(13, "late")]))
assert input_rows.calls == 5
assert pages.read(inout input_rows).is_none() and pages.read(inout input_rows).is_none()
assert input_rows.calls == 5

var exact = Events()
var pair = reader.batches(2, start = max - 3)
assert pair.read(inout exact) == Some(([(max - 3, 1)], [(max - 2, "late")]))
assert exact.calls == 2
assert pair.read(inout exact) == Some(([(max - 1, 3)], [(max, "late")]))
assert exact.calls == 4
assert pair.read(inout exact).is_none() and pair.read(inout exact).is_none()
assert exact.calls == 5

val (data, issues) = with val stream = files.lines(""):
    reader.partition_indexed(inout stream)
assert data.is_empty() and issues.length() == 1 and issues[0][0] == 0
""")
    execute(program, [(b"", 0, b"", b"")])

    reject("""from std import reader
with val rows = stdin.lines():
    ignore reader.partition_batch(inout rows, -1)
""", "E_LITERAL")

    # Nested Results are transferred, never silently dropped on the EOF path.
    nested = """from std import reader
struct Nested:
    var left: Bool = true

extend Nested:
    function next(inout self: Self) -> Option[Result[Result[Int, Text], Text]]:
        if not self.left:
            return None
        self.left = false
        return Some(Ok(Err("inner")))

var source = Nested()
var batches = reader.batches(1)
while case Some((items, errors)) = batches.read(inout source):
    for (number, item) in items:
        assert item == Err("inner")
    assert errors.is_empty()
"""
    program.write_text(nested)
    execute(program, [(b"", 0, b"", b"")])
    reject(nested.replace('assert item == Err("inner")', 'pass'), "E_MUST_USE")

    # The source would run forever if try_fold kept pulling after Err.
    program.write_text('''
from std import reader

struct Records:
    var calls: Int = 0

extend Records:
    function next(inout self: Self) -> Option[Result[Int, Text]]:
        self.calls += 1
        if self.calls == 1:
            return Some(Ok(5))
        if self.calls == 2:
            return Some(Err("stop"))
        return Some(Ok(100))

@entry
function main() -> ExitStatus:
    var rows = Records()
    match reader.try_fold(inout rows, 0, (a, v) => a + v):
        case Err(message):
            assert message == "stop"
        case Ok(_):
            return ExitStatus(1)
    assert rows.calls == 2
    return ExitStatus(0)
''')
    execute(program, [(b"", 0, b"", b"")])

    program.write_text('''from std import reader

@entry
function main() -> ExitStatus:
    with val chunks = stdin.chunks(3):
        match reader.try_fold(inout chunks, 0, (a, b) => a + (b.byte_length() as Int)):
            case Ok(n):
                assert n == 7
            case Err(_):
                return ExitStatus(1)
    return ExitStatus(0)
''')
    execute(program, [(b"\xffabcdef", 0, b"", b"")])

    program.write_text(counter + '''
var input = Counter(0)
val pair = with val items = enumerate(inout input, start = 10):
    defer:
        ignore items.next()
    items.next()
match pair:
    case Some((number, value)):
        assert number == 10
        assert value == 1
    case None:
        assert false
assert input.calls == 2
assert input.next() == Some(3)
''')
    execute(program, [(b"", 0, b"", b"")])
    reject(counter + '''var source = Counter(0)
val conflict = with val items = enumerate(inout source):
    source.next()
''', "E_ACCESS")
    reject(counter + '''var source = Counter(0)
val conflict = with val items = enumerate(inout source):
    val items = 1
    items
''', "E_NAME")

    reject(counter + "val input = Counter(0)\nfor n in input:\n    ignore n\n", "E_MUTABILITY")
    reject(counter + "for n in Counter(0):\n    ignore n\n", "E_ACCESS")
    reject(counter + '''function consume(take x: Counter):
    pass
var input = Counter(0)
for n in input:
    consume(take input)
    continue
''', "E_MOVE")
    reject('''function leak[S: Input[T], T](inout source: S) -> Option[S]:
    return None
with val stream = stdin.lines():
    ignore leak(inout stream)
''', "E_ACCESS")
    reject('''function wrong[S: Input[Int]](inout source: S):
    ignore source.next()
with val stream = stdin.lines():
    wrong(inout stream)
''', "E_INTERFACE")
    reject('''function pull[S: Input[T], T](inout source: S) -> Option[T]:
    return source.next()
with val stream = stdin.lines():
    pull(inout stream)
''', "E_MUST_USE")
    reject('''function pair[S: Input[T], T](inout a: S, inout b: S):
    ignore a.next()
    ignore b.next()
with val stream = stdin.lines():
    pair(inout stream, inout stream)
''', "E_ACCESS")

    reject('''function unchecked[S](inout source: S):
    ignore source.next()
function relay[S: Input[T], T](inout source: S):
    unchecked::[S](inout source)
with val stream = stdin.lines():
    relay(inout stream)
''', "E_ACCESS")

    # The next item after a bounded read is deliberately an error.
    program.write_text('''from std import reader

struct Box[T]:
    value: T

extend[T] Box[T]:
    function pair[A, B](self: Self, first: A, last: B) -> (T, A, B):
        return (self.value, first, last)

struct Feed:
    var calls: Int = 0

extend Feed:
    function next(inout self: Self) -> Option[Result[Int, Text]]:
        self.calls += 1
        if self.calls == 4:
            return Some(Err("bad record"))
        if self.calls > 5:
            return None
        return Some(Ok(self.calls))

function missing[A, B](value: A) -> Option[B]:
    return None

function inspect() -> Result[Bool, Text]:
    val empty: Option[Text] = missing::[Int](1)
    assert empty == None
    val produce: (Int) -> Option[Text] effects [] = missing::[Int]
    assert produce(2) == None
    val b = Box(5)
    assert b.pair::[Text]("hello", true) == (5, "hello", true)
    var feed = Feed()
    assert reader.window(inout feed, 100, 0)? == []
    assert feed.calls == 0
    assert reader.window::[Int](inout feed, 1, 2)? == [2, 3]
    assert feed.calls == 3
    match reader.read_up_to(inout feed, 10):
        case Err(reason):
            assert reason == "bad record"
        case Ok(_):
            return Ok(false)
    assert feed.calls == 4
    assert reader.read::[Int, Feed](inout feed)? == Some(5)
    assert reader.window(inout feed, 2, 2)? == []
    assert feed.calls == 6
    var other = Feed()
    match reader.window(inout other, 5, 1):
        case Err(reason):
            assert reason == "bad record"
        case Ok(_):
            return Ok(false)
    return Ok(other.calls == 4)

@entry
function main() -> ExitStatus:
    match inspect():
        case Ok(true):
            return ExitStatus(0)
        case Ok(_) | Err(_):
            return ExitStatus(1)
''')
    execute(program, [(b"", 0, b"", b"")])

    reject('''function missing[A, B](value: A) -> Option[B]:
    return None
ignore missing::[Int](1)
''', "E_INFER")
    reject('''function same[A, B](value: A, extra: B) -> A:
    return value
val bad: Text = same::[Int](1, true)
''', "E_TYPE")

    reject('''struct Pair[A, B]:
    left: A
    right: B
val value = Pair::[Int](1, true)
''', "E_INFER")

    # Persist both the index and whether the first item has been seen.
    program.write_text(counter + '''
function initial(inout calls: Int) -> UInt[64]:
    calls += 1
    return 40

function consume(inout rows: Reader[Text]):
    with val numbered = enumerate(inout rows, start = 100):
        for (i, r) in numbered:
            assert i == 100
            ignore r
            break
        for (i, r) in numbered:
            assert i == 101
            ignore r
            break

@entry
function main() -> ExitStatus:
    var calls = 0
    var x = Counter(0)
    with val items = enumerate(inout x, start = initial(inout calls)):
        for (i, n) in items:
            assert i == 40
            assert n == 1
            break
        for (i, n) in items:
            assert (i as Int) == n + 39
            if n == 2:
                continue
            break
    assert x.position == 3
    assert calls == 1
    with val end = enumerate(inout x, start = 18446744073709551614):
        for (i, n) in end:
            assert n == 4
            assert i == 18446744073709551614
            break
        for (i, n) in end:
            assert n == 5
            assert i == 18446744073709551615
        for (i, n) in end:
            return ExitStatus(1)
    assert x.calls == 7
    with val rows = stdin.lines():
        consume(inout rows)
        with val numbered = enumerate(inout rows):
            for (i, r) in numbered:
                assert i == 0
                ignore r
                break
        match rows.next():
            case Some(Ok(line)):
                assert line == "d"
            case None | Some(Err(_)):
                return ExitStatus(2)
    return ExitStatus(0)
''')
    execute(program, [(b"a\nb\nc\nd\n", 0, b"", b"")])

    scoped = counter + '''var x = Counter(0)
with val items = enumerate(inout x):
    '''
    for body in ["ignore x.next()", "ignore x", "val alias = items",
                 "x.position = 2", "for value in x:\n        ignore value",
                 "with val again = enumerate(inout x):\n        pass"]:
        reject(scoped + body + "\n", "E_ACCESS")
    reject(counter + '''val x = Counter(0)
with val items = enumerate(inout x):
    pass
''', "E_MUTABILITY")
    reject(counter + '''var x = Counter(0)
with val items = enumerate(x):
    pass
''', "E_ARGUMENT")
    reject('''struct Bad:
    var i: Int
extend Bad:
    function next(inout self: Self) -> Int:
        return self.i
var x = Bad(0)
with val items = enumerate(inout x):
    pass
''', "E_INTERFACE")
    reject('''from std import reader
with val rows = stdin.lines():
    with val items = enumerate(inout rows):
        ignore reader.read(inout rows)
''', "E_ACCESS")
    reject('''with val rows = stdin.lines():
    with val items = enumerate(inout rows):
        for (i, result) in items:
            ignore i
''', "E_MUST_USE")

    execute(Path(sample).with_name("numbered_rows.lsyn"), [
        (b"\nname\nAda\n\nLinus\n", 0, b"Header at 2: name\n3: Ada\n5: Linus\n", b""),
        (b"\n\n", 2, b"", b"Missing header\n"),
        (b"\nname\n\xff\n", 1, b"Header at 2: name\n", b"Cannot read line 3\n"),
        (b"\xff", 1, b"", b"Cannot read line 1\n"),
    ])

    program.write_text('''struct Dual:
    var position: Int

extend Dual:
    function iter(self: Self) -> Range[Int, Int]:
        return range(10, 12, 1)
    function next(inout self: Self) -> Option[Int]:
        self.position += 1
        if self.position > 2:
            return None
        return Some(self.position)

var x = Dual(0)
var total = 0
for n in x:
    total += n
assert total == 21
with val x = enumerate(inout x):
    for (i, n) in x:
        assert (i as Int) + 1 == n
assert x.position == 3
''')
    execute(program, [(b"", 0, b"", b"")])

    # Explicit Input searches must not dispatch to a competing iter() method.
    program.write_text("""from std import reader
struct Dual:
    var position: Int
extend Dual:
    function iter(self: Self) -> Range[Int, Int]:
        return range(10, 12, 1)
    function next(inout self: Self) -> Option[(UInt[64], Result[Int, Text])]:
        self.position += 1
        return Some((42, Ok(self.position)))

var d = Dual(0)
assert reader.find_numbered(inout d, n => n == 1) == Ok(Some((42,1)))
assert d.position == 1
assert reader.find_map_numbered(inout d, n => Some(n + 10)) == Ok(Some((42, 12)))
assert d.position == 2
""")
    execute(program, [(b"", 0, b"", b"")])

    # Resolve the original reader at different nesting depths.
    program.write_text('''with val rows = stdin.lines():
    with val numbered = enumerate(inout rows, start = 10):
        with val missing = files.lines(""):
            for (i, r) in numbered:
                assert i == 10
                match r:
                    case Ok(line):
                        assert line == "a"
                    case Err(_):
                        assert false
                break
        for (i, r) in numbered:
            assert i == 11
            match r:
                case Ok(line):
                    assert line == "b"
                case Err(_):
                    assert false
''')
    execute(program, [(b"a\nb\n", 0, b"", b"")])

    program.write_text('''function pull[S: Input[T], T](inout source: S) -> Option[T]:
    return source.next()

function relay[S: Input[T], T](inout source: S) -> Option[T]:
    return pull::[S, T](inout source)

function one[S: Input[(UInt[64], Result[Text, FileError])]](inout source: S) -> UInt[64]:
    for (number, item) in source:
        ignore item
        return number
    return 0

with val rows = stdin.lines():
    with val numbered = enumerate(inout rows, start = 10):
        match relay(inout numbered):
            case Some((number, Ok(line))):
                assert number == 10
                assert line == "a"
            case _:
                assert false
        assert one(inout numbered) == 11
        match numbered.next():
            case Some((number, Ok(line))):
                assert number == 12
                assert line == "c"
            case _:
                assert false
        for (number, item) in numbered:
            ignore item
            assert number == 13
''')
    execute(program, [(b'a\nb\nc\nd\n', 0, b"", b"")])

    program.write_text('''from std import reader
struct Counter:
    var count: Int
extend Counter:
    function next(inout self: Self) -> Option[Int]:
        self.count += 1
        if self.count > 4:
            return None
        return Some(self.count)

function combine(acc: Int, item: (UInt[64], Int)) -> Int:
    effects []
    return acc + (item[0] as Int) + item[1]

function pair[S: Input[T], T](inout left: S, inout right: S) -> (Option[T], Option[T]):
    return (left.next(), right.next())

var a = Counter(0)
var b = Counter(1)
with val left = enumerate(inout a, start = 10):
    with val right = enumerate(inout b, start = 20):
        val p = pair(right = inout right, left = inout left)
        assert p == (Some((10, 1)), Some((20, 2)))
        assert reader.fold(inout left, 0, combine) == 45
        assert right.next() == Some((21, 3))
assert a.count == 5
assert b.count == 3
''')
    execute(program, [(b'', 0, b"", b"")])

    reject(counter + '''function leak[S: Input[T], T](inout source: S) -> Option[S]:
    return None
var x = Counter(0)
with val items = enumerate(inout x):
    ignore leak(inout items)
''', "E_ACCESS")
    reject(counter + '''function twice[S: Input[T], T](inout a: S, inout b: S):
    ignore a.next()
    ignore b.next()
var x = Counter(0)
with val items = enumerate(inout x):
    twice(inout items, inout items)
''', "E_ACCESS")
    reject(counter + '''function conflict[S: Input[T], T](inout source: S, item: Option[T]):
    ignore item
var x = Counter(0)
with val items = enumerate(inout x):
    conflict(inout items, items.next())
''', "E_ACCESS")
    reject(counter + '''function wrong[S: Input[Int]](inout source: S):
    ignore source.next()
var x = Counter(0)
with val items = enumerate(inout x):
    wrong(inout items)
''', "E_INTERFACE")
    reject('''function pass_through[S: Input[T], T](inout source: S) -> Option[T]:
    return source.next()
with val rows = stdin.lines():
    with val items = enumerate(inout rows):
        pass_through(inout items)
''', "E_MUST_USE")

    # Keep both the error and the index over a function boundary, including
    # a reader token below another active stream.
    program.write_text('''function get[S: Input[T], T](inout rows: S) -> Option[T]:
    with val other = files.lines(""):
        return rows.next()
with val rows = stdin.lines():
    with val numbered = enumerate(inout rows, start = 1):
        match get(inout numbered):
            case Some((number, Ok(line))):
                assert number == 1
                assert line == "a"
            case _:
                assert false
        match get(inout numbered):
            case Some((number, Err(_))):
                assert number == 2
            case _:
                assert false
''')
    execute(program, [(b"a\n\xff\n", 0, b"", b"")])

    # Binary data and continuation on the original reader after the loan.
    program.write_text('''function consume[S: Input[T], T](inout source: S) -> Option[T]:
    return source.next()
function relay[S: Input[T], T](inout source: S) -> Option[T]:
    return consume::[S,T](inout source)
with val bytes = stdin.chunks(2):
    with val numbered = enumerate(inout bytes, start = 10):
        match relay(inout numbered):
            case Some((number, Ok(data))):
                assert number == 10
                assert data == b"ab"
            case _:
                assert false
        match numbered.next():
            case Some((number, Ok(data))):
                assert number == 11
                assert data == b"cd"
            case _:
                assert false
    match bytes.next():
        case Some(Ok(data)):
            assert data == b"ef"
        case _:
            assert false
''')
    execute(program, [(b"abcdef", 0, b"", b"")])

    # Grouping preserves encounter order per key, isolates mutable values
    # and leaves the item after the first error available to the caller.
    program.write_text('''from std import reader
from std.collections import Map

struct Sequence:
    var position: Int = 0

extend Sequence:
    function next(inout self: Self) -> Option[Int]:
        if self.position == 6:
            return None
        self.position += 1
        return Some(self.position)

@test
function grouped():
    var source = Sequence()
    val scale = 2
    val groups = reader.fold_by(inout source, x => x % scale, 10, (a, x) => a * 10 + x)
    assert groups.entries() == [(0, 10246), (1, 10135)]
    val empty = reader.fold_by(inout source, x => x, 0, (a, x) => a + x)
    assert empty.is_empty()

@test
function snapshots():
    var groups: Map[Text, List[Int]] = {}
    val initial = [7]
    groups.accumulate("z", initial, 1, (a, x) => a + [x])
    val original = groups
    groups.accumulate("a", initial, 3, (a, x) => a + [x])
    groups.accumulate("z", initial, 2, (a, x) => a + [x])
    assert groups.get("z") == Some([7, 1, 2])
    assert groups.get("a") == Some([7, 3])
    assert original.get("z") == Some([7, 1])
    assert initial == [7]

struct Feed:
    var calls: Int = 0

extend Feed:
    function next(inout self: Self) -> Option[Result[Int, Text]]:
        self.calls += 1
        if self.calls == 2:
            return Some(Err("bad record"))
        return Some(Ok(self.calls))

@test
function stop_on_error():
    var feed = Feed()
    match reader.try_fold_by(inout feed, x => x, 0, (a, x) => a + x):
        case Err(reason):
            assert reason == "bad record"
        case Ok(_):
            assert false
    assert feed.calls == 2
    match reader.read(inout feed):
        case Ok(Some(n)):
            assert n == 3
        case _:
            assert false

function guarded(total: Int, n: Int) -> Int:
    effects []
    assert n != 99
    return total + n

@test
function capacity():
    var m: Map[Text, Int] = {}
    ignore m.accumulate_bounded("b", 0, 2, guarded, max_groups = 2)
    ignore m.accumulate_bounded("a", 0, 1, guarded, max_groups = 2)
    ignore m.accumulate_bounded("a", 0, 4, guarded, max_groups = 2)
    val snapshot = m
    match m.accumulate_bounded("ab", 0, 99, guarded, max_groups = 2):
        case Err(limit):
            assert limit.max_groups == 2
        case Ok(_):
            assert false
    assert m.entries() == snapshot.entries()
    assert m.entries() == [("a", 5), ("b", 2)]

@test
function bounded():
    var source = Sequence()
    match reader.fold_by_bounded(inout source, x => x, 0, guarded, max_groups = 2):
        case Err(limit):
            assert limit.max_groups == 2
        case Ok(_):
            assert false
    assert source.next() == Some(4)
    match reader.fold_by_bounded(inout source, x => x, 0, guarded, max_groups = 0):
        case Err(limit):
            assert limit.max_groups == 0
        case Ok(_):
            assert false
    assert source.next() == Some(6)
    match reader.fold_by_bounded(inout source, x => x, 0, guarded, max_groups = 0):
        case Ok(groups):
            assert groups.is_empty()
        case Err(_):
            assert false

@test
function bounded_failure():
    var feed = Feed()
    match reader.try_fold_by_bounded(inout feed, x => x, 0, guarded, max_groups = 1):
        case Err(reader.GroupError.Read(reason)):
            assert reason == "bad record"
        case _:
            assert false
    assert feed.calls == 2
    match reader.try_fold_by_bounded(inout feed, x => x, 0, guarded, max_groups = 1):
        case Err(reader.GroupError.Limit(limit)):
            assert limit.max_groups == 1
        case _:
            assert false
    assert feed.calls == 4
''')
    for mode in ("--both", "--aot"):
        result = subprocess.run([cli, "test", mode, program], capture_output=True, timeout=30)
        assert not result.returncode and b"6 passed, 0 failed" in result.stdout, result

    reject('''from std import reader
function noisy(line: Text) -> Text:
    ignore console.write_line(line)
    return line

with val rows = stdin.lines():
    ignore reader.try_fold_by(inout rows, noisy, 0, (a, line) => a + 1)
''', "E_EFFECT")
