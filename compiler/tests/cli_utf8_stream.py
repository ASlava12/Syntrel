"""Cross-check stream decoding against Python's strict UTF-8 decoder."""
from pathlib import Path
import subprocess
import sys
import tempfile


def commands(source, *options):
    binary = root / "app"
    subprocess.run([cli, "build", *options, source, binary], check=True, timeout=30)
    return [[cli, mode, *options, source] for mode in ("start", "start-jit")] + [[binary]]


def check(programs, data, echo=False):
    path.write_bytes(data)
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as error:
        status = 1
        output = data[:error.start] if echo else b""
        output += f"Invalid UTF-8 at byte {error.start}\n".encode()
    else:
        status = 0
        output = data if echo else f"{len(text)} scalars, {len(data)} bytes\n".encode()
    for command in programs:
        result = subprocess.run([*command, path], capture_output=True, timeout=30)
        if (result.returncode, result.stdout, result.stderr) != (status, output, b""):
            raise AssertionError((command, data[-20:], result.returncode, result.stdout[:100], result.stderr[:300]))


cli, source = sys.argv[1:]
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    path = root / "данные.txt"
    programs = commands(source, "--blob-live-bytes", "66560")
    check(programs, b"")
    check(programs, "a😀\u0301\r\n\x00é中".encode() * 400000)
    for position in range(1, 4):
        prefix = b"a" * (65536 - position)
        check(programs, prefix + "😀ф".encode())
        check(programs, prefix + "😀".encode()[:position])
        check(programs, prefix + "😀".encode()[:position] + b"X")

    # Exercise the lower bound for E0 and the upper bound for ED across
    # the reader boundary. Check missing and malformed continuations too.
    for position in (1, 2):
        prefix = b"a" * (65536 - position)
        for scalar in ("\u0800", "\ud7ff"):
            encoded = scalar.encode()
            check(programs, prefix + encoded + b"z")
            check(programs, prefix + encoded[:position])
            check(programs, prefix + encoded[:position] + b"X")
        for invalid in (b"\xe0\x9f\xbf", b"\xed\xa0\x80"):
            check(programs, prefix + invalid)

    echo = root / "echo.lsyn"
    echo.write_text("""@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    for part in files.text_chunks(args[0], 1):
        match part:
            case Ok(text):
                assert text.scalar_length() == 1
                console.write(text)?
            case Err(FileError.InvalidUtf8(offset)):
                console.write_line(f"Invalid UTF-8 at byte {offset}")?
                return Ok(ExitStatus(1))
            case Err(_):
                return Ok(ExitStatus(3))
    return Ok(ExitStatus(0))
""")
    programs = commands(echo)
    for suffix in (b"", b"\x80", b"\xc0\xaf", b"\xe0\x80\x80", b"\xed\xa0\x80",
                   b"\xf4\x90\x80\x80", b"\xf0\x9f\x8c", b"\xe2x", b"\xff"):
        check(programs, "零\x00é😀".encode() + suffix, echo=True)
    check(commands(echo, "--file-io-bytes", "4"), "😀".encode(), echo=True)
    for command in commands(echo, "--file-io-bytes", "3"):
        result = subprocess.run([*command, path], capture_output=True, timeout=10)
        if result.returncode != 1 or result.stdout or b"E_LIMIT" not in result.stderr:
            raise AssertionError(result)

    # Keep every prefix live across 64 readers. The invalid suffix is still
    # charged as physical I/O, even when the returned Text is only one byte.
    retain = Path(__file__).parent / "fixtures" / "retain_prefixes.lsyn"
    path.write_bytes(b"a\xff" + b"x" * (2**20 - 2))
    # The last read needs two bytes to encounter the invalid byte. With
    # only one left, it yields "a" then reports a budget error on the probe.
    for credit in (64 * 2**20, 63 * 2**20 + 2, 63 * 2**20 + 1):
        for command in commands(retain, "--file-io-bytes", str(credit)):
            result = subprocess.run([*command, path], capture_output=True, timeout=30)
            if credit == 63 * 2**20 + 1:
                if result.returncode != 1 or result.stdout or b"E_LIMIT" not in result.stderr:
                    raise AssertionError((command, result))
            elif (result.returncode, result.stdout, result.stderr) != (0, b"ok\n", b""):
                raise AssertionError((command, result))
