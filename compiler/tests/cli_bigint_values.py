"""Cross-check wide Int literals, arguments and decimal rendering with Python."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
if hasattr(sys, "set_int_max_str_digits"):
    sys.set_int_max_str_digits(100000)


def run(*cmd, error=None):
    p = subprocess.run(cmd, capture_output=True, timeout=60)
    if p.returncode != int(error is not None) or (error and error not in p.stderr):
        raise AssertionError((cmd[:2], p.returncode, p.stderr[:1000]))
    return p.stdout


with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "numbers.lsyn"
    app = Path(work) / "numbers"
    rng = random.Random(338)
    widths = (1023, 1024, 1025, 2047, 2048, 2049, 4095, 4096, 4097, 65535, 65536, 65537, 131073)
    numbers = [(1 << n) + rng.getrandbits(n) for n in widths]
    numbers.extend((1 << 65536, -(1 << 65536), 10**20000-1, 10**20000, 10**20000+1))
    numbers.extend(-v for v in numbers[:len(widths)])
    expected = "".join(f"{n}\n" for n in numbers).encode()
    source.write_text("".join(f'console.write_line(f"{{{hex(n)}}}")?\n' for n in numbers))
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        out = run(*cmd)
        assert out == expected, (cmd, len(out), len(expected))
    run(cli, "start-jit", "--blob-bytes", "4096", source, error=b"Text/Bytes value exceeds byte budget")

    source.write_text("function echo(n: Int) -> Int:\n    return n\n")
    number = numbers[12]
    for mode in ("run", "jit"):
        for spelling in (str(number), hex(number), oct(-number), bin(numbers[10])):
            out = run(cli, mode, source, "echo", spelling)
            assert out == f"{int(spelling, 0)}\n".encode()

    if "--million" in sys.argv:
        digits = "9876543210" * 100000
        source.write_text('val amount = ' + digits + '\nconsole.write_line(f"{amount}")?\n')
        run(cli, "build", source, app)
        for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
            assert run(*cmd) == (digits + "\n").encode()

    if "--radices" in sys.argv:
        # Probe both sides of the parser switch and partial high words.
        sizes = [*range(255, 262), *range(270, 277), 319, 320, 321]
        sizes += [base + delta for base in (512, 1024, 4096, 16384) for delta in (-1, 0, 1)]
        for spec, radix in (("b", 2), ("o", 8), ("d", 10), ("x", 16)):
            rng = random.Random(338)
            cases = []
            for size in sizes:
                start, end = radix ** (size-1), radix ** size
                for magnitude in (start, end-1, rng.randrange(start, end)):
                    for value in (magnitude, -magnitude):
                        cases.append((format(value, "#_" + spec), str(value)))
            source.write_text("".join(f'console.write_line(f"{{{s}}}")?\n' for s, _ in cases))
            expected = "".join(n + "\n" for _, n in cases).encode()
            run(cli, "build", source, app)
            for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
                assert run(*cmd) == expected

    # Text input uses the standard library, independently of literal parsing.
    source.write_text("""from std import numbers
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    for row in stdin.lines():
        match row:
            case Ok(line):
                match numbers.parse_int(line):
                    case Ok(value):
                        stdout.write_line(f"{value}")?
                    case Err(reason):
                        stdout.write_line(f"{reason}")?
            case Err(_):
                return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
""")
    run(cli, "build", source, app)
    spellings = ["-0", "+" + "0" * 25000 + "42", "-" + "0" * 4097, "9" * 19,
                 "1" + "0" * 4096 + "1", "9" * 4097 + "x", "2" * 4100 + "٤"]
    for size in (18, 19, 20, 37, 38, 39, 75, 76, 77, 4095, 4096, 4097, 20000):
        spellings.append("-" + "".join(rng.choices("0123456789", k=size)))
    payload = "".join(s + "\n" for s in spellings).encode()
    expected = "".join((str(int(s)) if s.isascii() and s[-1].isdigit() else "InvalidSyntax")
                       + "\n" for s in spellings).encode()
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        p = subprocess.run(cmd, input=payload, capture_output=True, timeout=60)
        assert p.returncode == 0 and not p.stderr and p.stdout == expected, (cmd, p.stderr[:300])

    # The sign doesn't consume the optional digit quota. Leading zeros do.
    source.write_text(f"""from std import json, numbers, list
assert numbers.parse_int_limited("+009", max_digits = 3) == Ok(9)
assert numbers.parse_int_limited("-0000", 3) == Err(numbers.IntParseError.TooLong)
assert numbers.parse_int_limited("0", 0) == Err(numbers.IntParseError.TooLong)
assert numbers.parse_int_limited("+", 0) == Err(numbers.IntParseError.InvalidSyntax)
assert numbers.parse_int_limited("12x", 2) == Err(numbers.IntParseError.InvalidSyntax)
assert numbers.parse_int_limited("123x", 2) == Err(numbers.IntParseError.TooLong)
assert list.try_map(["1", "-02"], numbers.parse_int) == Ok([1, -2])
val data = "{'9' * 4097}"
assert numbers.parse_int_limited(data, 4096) == Err(numbers.IntParseError.TooLong)
assert json.deserialize::[Int](data) == Ok(10 ** 4097 - 1)
assert json.deserialize::[UInt[8]](data) == Err(json.BindError.OutOfRange(0))
assert json.deserialize::[Int]("3.2") == Err(json.BindError.Expected("integer", 0))
assert numbers.parse_int_limited(data, 4097) == Ok(10 ** 4097 - 1)
""")
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        assert run(*cmd) == b""
    # Decimal input at fixed width must never wrap, even with a wrapping
    # arithmetic policy. Check boundary values against Python at limb boundaries.
    cases = ['''from std import json
const PORT: Result[UInt[16], IntegerParseError] = "65535".parse_int()
assert PORT == Ok(65535 as UInt[16])
assert "1x".parse_int::[UInt[8]](max_bytes = 1) == Err(IntegerParseError.TooLong)
assert "é".parse_int::[Int[9]](max_bytes = 1) == Err(IntegerParseError.TooLong)
assert "é".parse_int::[Int[9]](max_bytes = 2) == Err(IntegerParseError.InvalidSyntax)
assert "256".parse_int::[Wrapping[UInt[8]]]() == Err(IntegerParseError.OutOfRange)
assert "-129".parse_int::[Saturating[Int[8]]]() == Err(IntegerParseError.OutOfRange)
assert json.deserialize::[UInt[8]]("-0") == Ok(0 as UInt[8])
assert json.deserialize::[UInt[8]]("1e2") == Err(json.BindError.Expected("integer", 0))
assert json.deserialize::[UInt[8]]("-1") == Err(json.BindError.OutOfRange(0))
''']
    for width in (1, 7, 8, 9, 31, 32, 63, 64, 65, 95, 96, 127, 128, 129, 257, 1025):
        for signed in (False, True):
            target = ("Int" if signed else "UInt") + f"[{width}]"
            top = 1 << (width - signed)
            lo, hi = (-top if signed else 0), top - 1
            for n in (lo - 1, lo, hi, hi + 1, rng.randint(lo, hi)):
                expr = f'"{n}".parse_int::[{target}]()'
                if lo <= n <= hi:
                    cases.append(f'assert {expr} == Ok({n} as {target})')
                else:
                    cases.append(f'assert {expr} == Err(IntegerParseError.OutOfRange)')
    source.write_text("\n".join(cases) + "\n")
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        assert run(*cmd) == b""

    source.write_text("""@entry
function main() -> Result[Unit]:
    for row in stdin.lines():
        val value: Result[UInt[64], IntegerParseError] = row?.parse_int()
        match value:
            case Ok(n):
                stdout.write_line(f"{n}")?
            case Err(reason):
                stdout.write_line(f"{reason}")?
    return Ok(())
""")
    spellings = ["", " ", "+", "-", "-0", "+0001", "12_3", "0x10", "0 ", "١", "1\x00",
                 "-9", "0"*10000+"5", str(2**64-1), str(2**64), "9"*20000, "9"*20000+"x"]
    expected = ["InvalidSyntax"]*4 + ["0", "1"] + ["InvalidSyntax"]*5 + [
        "OutOfRange", "5", str(2**64-1), "OutOfRange", "OutOfRange", "InvalidSyntax"]
    for text, answer in [
        ("--0", "InvalidSyntax"), ("+-1", "InvalidSyntax"), ("-" + "0"*128, "0"),
        ("+00018446744073709551615", str(2**64 - 1)),
        ("00018446744073709551616", "OutOfRange"),
        ("18446744073709551616x", "InvalidSyntax"),
        ("-18446744073709551615x", "InvalidSyntax"),
        ("0"*128 + "-1", "InvalidSyntax"),
    ]:
        spellings.append(text)
        expected.append(answer)
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        result = subprocess.run(cmd, input=("\n".join(spellings)+"\n").encode(), capture_output=True, timeout=60)
        assert not result.returncode and not result.stderr and result.stdout.decode().splitlines() == expected, result

    for expression, error in [
        ('"1".parse_int::[Int]()', b"E_TYPE"),
        ('"1".parse_int::[Float[64]]()', b"E_TYPE"),
        ('"1".parse_int::[Int[16]](true)', b"E_TYPE"),
        ('"1".parse_int::[Int[16]](max_digits = 5)', b"E_ARGUMENT"),
        ('"1".parse_int::[Int[16]](1, 2)', b"E_ARGUMENT"),
        ('b"1".parse_int::[Int[16]]()', b"E_NAME"),
    ]:
        source.write_text(f"val parsed = {expression}\nignore parsed\n")
        run(cli, "check", source, error=error)
