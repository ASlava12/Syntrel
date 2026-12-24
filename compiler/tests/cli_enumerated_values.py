"""Saved enumeration values across functions, snapshots and protocol bounds."""
from pathlib import Path
import subprocess
import sys
import tempfile


cli, sample = sys.argv[1:]


def execute(source, expected):
    binary = root / source.stem
    subprocess.run([cli, "build", source, binary], check=True, timeout=30)
    for command in ([cli, "start", source], [cli, "start-jit", source], [binary]):
        p = subprocess.run(command, input=b"", capture_output=True, timeout=15)
        if (p.returncode, p.stdout, p.stderr) != (0, expected, b""):
            raise AssertionError((command, p.returncode, p.stdout, p.stderr))


def reject(source, code):
    path = root / "invalid.lang"
    path.write_text(source)
    p = subprocess.run([cli, "check", path], capture_output=True, timeout=10)
    if p.returncode != 1 or code not in p.stderr:
        raise AssertionError((source, code, p.returncode, p.stderr))


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    execute(Path(sample), "1 first\n2 second\n10 1 first\n11 2 second\n0 🌳\n1 a\n7 3\n8 2\n9 1\n".encode())
    source = root / "saved.lang"
    source.write_text('''struct Countdown:
    n: Int

impl Iterator[Int] for Countdown:
    function next(self: Self) -> Option[(Int, Self)]:
        if self.n == 0:
            return None
        return Some((self.n, Countdown(self.n - 1)))

struct Count:
    n: Int

impl Iterable[Countdown] for Count:
    function iter(self: Self) -> Countdown:
        return Countdown(self.n)

function make(inout calls: UInt[64]) -> Enumerated[Count]:
    calls += 1
    return enumerate(Count(2), calls)

function number[T](data: List[T]) -> Enumerated[List[T]]:
    return enumerate(data)

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    var calls: UInt[64] = 0
    for (i, (j, value)) in enumerate(make(inout calls), start = 10):
        stdout.write_line(f"{i} {j} {value}")?
    assert calls == 1
    val values: List[Result[Int, Text]] = [Ok(2), Err("error")]
    val saved = number(values)
    var lines: List[Text] = []
    for (i, item) in saved:
        match item:
            case Ok(n):
                lines.append(f"{i} {n}")
            case Err(message):
                lines.append(f"{i} {message}")
    for line in lines:
        stdout.write_line(line)?
    val huge = enumerate(range(0, 100000000000000000000000000000000))
    for (i, item) in huge:
        assert i == 0 and item == 0
        break
    return Ok(ExitStatus(0))
''')
    execute(source, b"10 1 2\n11 2 1\n0 2\n1 error\n")
    reject('''function bad(data: List[Result[Int, Text]]) -> Int:
    val saved = enumerate(data)
    for (i, item) in saved:
        ignore item
        break
    return 0
''', b"E_MUST_USE")
    reject('''function escape(data: List[Text]) -> Int:
    match data:
        case [_, *rest]:
            val saved = enumerate(rest)
            ignore saved
        case _:
            return 0
    return 1
''', b"E_ACCESS")
    reject('''function bad() -> Int:
    val saved = enumerate(stdin.lines())
    return 0
''', b"E_ACCESS")
    reject('''struct Invalid:
    n: Int
extend Invalid:
    function next(self: Self) -> Int:
        return self.n
function bad() -> Int:
    val saved = enumerate(Invalid(1))
    return 0
''', b"E_INTERFACE")
