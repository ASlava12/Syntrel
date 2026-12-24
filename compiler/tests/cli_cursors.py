"""Cross-engine tests of explicit Iterator cursors and opaque core state."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, sample = sys.argv[1:]


def execute(path, expected, error=None):
    binary = root / path.stem
    subprocess.run([cli, "build", path, binary], check=True, timeout=30)
    for command in ([cli, "start", path], [cli, "start-jit", path], [binary]):
        p = subprocess.run(command, input=b"", capture_output=True, timeout=15)
        if p.stdout != expected or p.returncode != int(error is not None) or (
                error not in p.stderr if error else p.stderr):
            raise AssertionError((command, p.returncode, p.stdout, p.stderr))


def reject(source, code):
    path = root / "bad.lang"
    path.write_text(source)
    p = subprocess.run([cli, "check", path], capture_output=True, timeout=10)
    if p.returncode != 1 or code not in p.stderr:
        raise AssertionError((source, code, p.returncode, p.stderr))


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    execute(Path(sample), "2 apple\n3 pear\n0 🌳 1 猫\n".encode())
    source = root / "cursors.lang"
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

    source.write_text((Path(__file__).parent / "fixtures" / "collect.lang").read_text())
    execute(source, b"")
    # Exercise every octet, including the UTF-8 invalid range, in wire order.
    payload = "".join(f"\\x{byte:02x}" for byte in range(256))
    source.write_text('''@entry
function main():
    val raw = b"PAYLOAD"
    match raw.to_array(256):
        case Some(items):
            assert items.to_bytes() == raw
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
    ignore items.to_bytes(1)
""", b"E_ARGUMENT")
    reject("""function bad(data: Bytes, n: Int):
    ignore data.to_array(n)
""", b"E_TYPE")
    for arg, code in (("n", b"E_TYPE"), ("-1", b"E_ARGUMENT"), ("true", b"E_TYPE"),
                      ("", b"E_ARGUMENT"), ("1, 2", b"E_ARGUMENT"), ("999999999999", b"E_LIMIT")):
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

    source.write_text((Path(__file__).parent / "fixtures" / "lazy_iter.lang").read_text())
    execute(source, b"")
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
