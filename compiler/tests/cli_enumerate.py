"""Cross-engine indexing, error propagation, shadowing and overflow."""
from pathlib import Path
import subprocess
import sys
import tempfile


cli, sample = sys.argv[1:]


def execute(source, expected, diagnostic=None):
    binary = root / source.stem
    subprocess.run([cli, "build", source, binary], check=True, timeout=30)
    for command in ([cli, "start", source], [cli, "start-jit", source], [binary]):
        p = subprocess.run(command, input=b"", capture_output=True, timeout=15)
        if p.stdout != expected or p.returncode != int(diagnostic is not None) or (
                diagnostic not in p.stderr if diagnostic else p.stderr):
            raise AssertionError((command, p.returncode, p.stdout, p.stderr))


def reject(source, code):
    path = root / "invalid.lsyn"
    path.write_text(source)
    p = subprocess.run([cli, "check", path], capture_output=True, timeout=10)
    if p.returncode != 1 or code not in p.stderr:
        raise AssertionError((source, code, p.returncode, p.stderr))


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    execute(Path(sample), b"1 one\n2 two\n")
    overflow = root / "overflow.lsyn"
    overflow.write_text('''@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    for (i, _) in enumerate("xy", 18446744073709551615):
        stdout.write_line(f"{i}")?
    return Ok(ExitStatus(0))
''')
    execute(overflow, b"18446744073709551615\n", b"E_OVERFLOW")
    shadow = root / "shadow.lsyn"
    shadow.write_text('''function enumerate(n: Int) -> List[Int]:
    return [n]

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    for item in enumerate(42):
        stdout.write_line(f"{item}")?
    return Ok(ExitStatus(0))
''')
    execute(shadow, b"42\n")
    for args, code in [("", b"E_ARGUMENT"), ('"x", base = 1', b"E_ARGUMENT"),
                       ('"x", 1, 2', b"E_ARGUMENT"), ('"x", true', b"E_TYPE")]:
        reject(f"function bad() -> Int:\n    for _ in enumerate({args}):\n        continue\n    return 0\n", code)
    reject('''function bad() -> Int:
    for (number, _) in enumerate(stdin.lines()):
        ignore number
    return 0
''', b"E_MUST_USE")
    reject('''function bad(data: List[Result[Int, Text]], start: Result[UInt[64], Text]) -> Result[Int, Text]:
    for (i, item) in enumerate(data, start?):
        ignore item
    return Ok(0)
''', b"E_MUST_USE")
    custom = root / "custom.lsyn"
    custom.write_text('''struct Counter:
    remaining: Int

impl Iterator[Int] for Counter:
    function next(self: Self) -> Option[(Int, Self)]:
        if self.remaining == 0:
            return None
        return Some((self.remaining, Counter(self.remaining - 1)))

function make_cursor(inout tick: UInt[64]) -> Counter:
    tick += 1
    return Counter(3)

function offset(inout tick: UInt[64]) -> UInt[64]:
    tick += 1
    return tick

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    var tick: UInt[64] = 0
    for (i, n) in enumerate(make_cursor(inout tick), start = offset(inout tick)):
        stdout.write_line(f"{i} {n}")?
    assert tick == 2
    val words: List[Text] = ["skip", "a", "b"]
    match words:
        case [_, *rest]:
            for (i, word) in enumerate(rest):
                stdout.write_line(f"{i} {word}")?
        case _:
            return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
''')
    execute(custom, b"2 3\n3 2\n4 1\n0 a\n1 b\n")

    overflow.write_text('''struct Counter:
    var n: Int
extend Counter:
    function next(inout self: Self) -> Option[Int]:
        self.n += 1
        return Some(self.n)
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    var x = Counter(0)
    with val numbered = enumerate(inout x, start = 18446744073709551615):
        for (i, _) in numbered:
            stdout.write_line(f"{i}")?
            break
        for (i, _) in numbered:
            stdout.write_line(f"{i}")?
            break
    return Ok(ExitStatus(0))
''')
    execute(overflow, b"18446744073709551615\n", b"E_OVERFLOW")
