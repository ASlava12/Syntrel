"""Iteration library errors point to the active caller, even after site replay."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cli = sys.argv[1]
manual = '''@entry
function main() -> ExitStatus:
    val max: UInt[64] = 18446744073709551615
    val cursor = enumerate(enumerate("xx", max), 1).iter()
    match cursor.next():
        case Some((_, rest)):
            ignore rest.next()
        case None:
            return ExitStatus(1)
    return ExitStatus(0)
'''
overflow = "error[E_OVERFLOW]: checked arithmetic overflow for UInt[64]"


def check(command, message, line, column):
    p = subprocess.run(command, capture_output=True, text=True, timeout=15)
    location = f"here: {source}:{line}:{column}"
    if (p.returncode != 1 or message not in p.stderr or location not in p.stderr
            or "<core:iteration>" in p.stderr):
        raise AssertionError((command, p.returncode, message, location, p.stderr))


def across_modes(program, message, line, column):
    source.write_text(program)
    for mode in ("start", "start-jit"):
        check([cli, mode, source], message, line, column)
    subprocess.run([cli, "build", source, binary], check=True, timeout=30)
    check([binary], message, line, column)


with tempfile.TemporaryDirectory() as work:
    root = Path(work).resolve()
    source = root / "iteration.lsyn"
    binary = root / "app"
    numbered = '''struct Source:
    var n: Int
extend Source:
    function next(inout self: Self) -> Option[Int]:
        self.n += 1
        return Some(self.n)
var s = Source(0)
with val items = enumerate(inout s, start = 18446744073709551615):
    ignore items.next()
    ignore items.next()
'''
    across_modes("""@entry
function main() -> ExitStatus:
    for x in range(0, step = 0):
        ignore x
    return ExitStatus(0)
""", "error[E_ASSERT]: assertion failed: range step must not be zero", 3, 14)
    across_modes(numbered, overflow, 10, 12)
    across_modes('''@entry
function main() -> ExitStatus:
    for x in range(0, 3, 0):
        ignore x
    return ExitStatus(0)
''', "error[E_ASSERT]: assertion failed: range step must not be zero", 3, 14)
    across_modes('''@entry
function main() -> ExitStatus:
    val create: (Int, Int, Int) -> Range[Int, Int] effects [] = range::[Int, Int]
    ignore create(0, 4, 0)
    return ExitStatus(0)
''', "error[E_ASSERT]: assertion failed: range step must not be zero", 4, 12)
    # Both loops instantiate the same cursor. Only the second requests
    # another element. A static association with the first site is wrong.
    across_modes('''@entry
function main() -> ExitStatus:
    val max: UInt[64] = 18446744073709551615
    val cursor = enumerate("ab", max).iter()
    for x in cursor:
        break
    for x in cursor:
        continue
    return ExitStatus(0)
''', overflow, 7, 5)
    across_modes('''struct Bad:
    n: UInt[8]

impl Iterator[UInt[8]] for Bad:
    function next(self: Self) -> Option[(UInt[8], Self)]:
        return Some((self.n + 1, self))

@entry
function main() -> ExitStatus:
    for x in enumerate(Bad(255)).iter():
        ignore x
    return ExitStatus(0)
''', "error[E_OVERFLOW]: checked arithmetic overflow for UInt[8]", 6, 29)
    across_modes(manual, overflow, 7, 20)

    for program, line, column in [(manual, 7, 20), (numbered, 10, 12)]:
        source.write_text(program)
        session = subprocess.Popen([cli, "build", "--session", source, binary], text=True,
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            for delta in (0, 2):
                if delta:
                    source.write_text("# move all call sites\n\n" + program)
                    session.stdin.write("\n")
                    session.stdin.flush()
                for report in session.stdout:
                    if report.startswith("error["):
                        raise AssertionError(report)
                    if report.startswith("AOT object "):
                        if delta and not re.search(r"functions: [1-9]\d* reused, 0 generated", report):
                            raise AssertionError(report)
                        break
                else:
                    raise AssertionError("missing build report")
                check([binary], overflow, line + delta, column)
            session.communicate(":quit\n", timeout=10)
            if session.returncode:
                raise AssertionError(session.returncode)
        finally:
            if session.poll() is None:
                session.kill()
                session.wait()

    # Keep byte-based machine locations and align the excerpt in display cells.
    for text, cells in (("Привет 猫 e\u0301", 11), ("猫" * 100, None)):
        prefix = f'    val pair = ("{text}", '
        source.write_text(f"function bad() -> Int:\n{prefix}missing)\n    return 0\n")
        p = subprocess.run([cli, "check", source], capture_output=True, text=True, timeout=10)
        if p.returncode != 1 or f":2:{len(prefix.encode()) + 1}" not in p.stderr:
            raise AssertionError(p.stderr)
        excerpt, underline = [line[5:] for line in p.stderr.splitlines() if line.startswith("   | ")]
        if "?" in excerpt or "猫" not in excerpt:
            raise AssertionError(p.stderr)
        width = (3 + 2 * excerpt.count("猫") + len('", ') if cells is None
                 else len(prefix) - len(text) + cells)
        if underline != " " * width + "^" * len("missing"):
            raise AssertionError((p.stderr, width))
    for raw in (b"\xff", b"\x1b", "\u202e".encode()):
        source.write_bytes(b"# words " + raw + b" end\n")
        p = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        if p.returncode != 1 or raw in p.stderr or b"# words ? end" not in p.stderr:
            raise AssertionError(p.stderr)

    # Packed calls and relocated component metadata use separate wrappers.
    source.write_text('''module iteration
public function last(start: UInt[64]) -> UInt[64]:
    var result = start
    for (i, _) in enumerate("あい", start).iter():
        result = i
    return result
''')
    limit = str(2**64 - 1)
    for mode in ("run", "jit"):
        check([cli, mode, source, "last", limit], overflow, 4, 5)
    if sys.platform in ("darwin", "linux"):
        image = root / "last.nlang"
        subprocess.run([cli, "build-component", source, "last", image], check=True, timeout=30)
        p = subprocess.run([cli, "run-component", source, "last", image, limit],
                           capture_output=True, text=True, timeout=15)
        if p.returncode != 1 or overflow not in p.stderr or f"at {source}:4:5" not in p.stderr:
            raise AssertionError(p.stderr)
