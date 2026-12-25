"""Unicode field boundaries and CTest stream aggregation in all execution modes."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, source = sys.argv[1:]


def commands(program, *limits):
    exe = root / "app"
    subprocess.run([cli, "build", *limits, program, exe], timeout=30, check=True)
    return [[cli, mode, *limits, program] for mode in ("start", "start-jit")] + [[exe]]


def run(cmd, data, expected, status=0, error=b""):
    result = subprocess.run(cmd, input=data, capture_output=True, timeout=30)
    assert (result.returncode, result.stdout, result.stderr) == (status, expected, error), result


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    probe = root / "fields.lsyn"
    probe.write_text(r'''from std import text, list
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val s = "  猫　🌳 "
    assert s.trim_byte_range() == (2 as UInt[64], 12 as UInt[64])
    assert s.next_field_byte_range(0) == Some((2 as UInt[64], 5 as UInt[64]))
    assert s.next_field_byte_range(3) == None
    assert s.next_field_byte_range(5) == Some((8 as UInt[64], 12 as UInt[64]))
    assert s.next_field_byte_range(12) == None
    assert s.next_field_byte_range(18446744073709551615) == None
    assert text.trim(s) == "猫　🌳"
    assert text.trim("　 ") == ""
    assert list.collect(text.split_whitespace("")).is_empty()
    assert list.collect(text.split_whitespace("  \t\r\n")).is_empty()
    val words = text.split_whitespace(s)
    assert list.collect_up_to(words, 1) == ["猫"]
    assert list.collect(words) == ["猫", "🌳"]
    for row in stdin.lines():
        match row:
            case Ok(line):
                for part in text.split_whitespace(line):
                    stdout.write_line(part)?
            case Err(_):
                return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
''')
    spaces = [c for c in range(0x3100) if chr(c).isspace() and c not in (28, 29, 30, 31)]
    assert len(spaces) == 25
    payload = "".join("猫" + chr(c)*2 + "🌳\0\u200b" + chr(c) for c in spaces).encode()
    for cmd in commands(probe):
        run(cmd, payload, ("猫\n🌳\0\u200b\n"*25).encode())
    probe.write_text('''from std import text, list
@entry
function main() -> Result[ExitStatus, FileError]:
    for row in stdin.lines():
        assert list.collect_up_to(text.split_whitespace(row?), 1) == ["first"]
    return Ok(ExitStatus(0))
''')
    for cmd in commands(probe, "--steps", "2000", "--list-elements", "1"):
        run(cmd, b"first " + b"tail " * 10000, b"")

    rows = (b"Test project /tmp/build\n  Start 1: a\n"
            b" 1/4 Test #1: a ........ Passed  0.32 sec\n"
            b" 2/4 Test #2: b ........***Failed 10.02 sec\n"
            b" 3/4 Test #3: c ........ ***Timeout 10.02 sec\n"
            b" 4/4 Test #4: d ........***Skipped  0.00 sec\n")
    for cmd in commands(source):
        run(cmd, rows, b'{"passed":1,"failed":2,"skipped":1,"slowest":"b","centiseconds":1002}\n')
        run(cmd, b"", b'{"passed":0,"failed":0,"skipped":0,"slowest":"","centiseconds":0}\n')
        run(cmd, rows.replace(b"10.02", b"xx"), b"", 2, b"Invalid test result on line 4\n")
        run(cmd, rows + b"\xff", b"", 1, b"Cannot read line 7\n")

    for expression, code in [
        ('"ab".next_field_byte_range(0 as UInt[8])', b"E_TYPE"),
        ('"ab".next_field_byte_range()', b"E_ARGUMENT"),
        ('"ab".trim_byte_range(0)', b"E_ARGUMENT"),
        ('b"ab".trim_byte_range()', b"E_NAME"),
    ]:
        probe.write_text(f"val value = {expression}\n")
        result = subprocess.run([cli, "check", probe], capture_output=True, timeout=30)
        assert result.returncode == 1 and code in result.stderr, result
