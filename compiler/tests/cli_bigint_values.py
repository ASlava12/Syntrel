"""Cross-check wide Int literals, arguments and decimal rendering with Python."""
from pathlib import Path
import operator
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
    # Exercise both operand orders with a dynamic argument and Python as oracle.
    boundaries = [-2**80, -2**63, -1, 0, 200, 2**63 - 1, 2**80 + 3]
    operations = [("==", operator.eq), ("!=", operator.ne), ("<", operator.lt),
                  ("<=", operator.le), (">", operator.gt), (">=", operator.ge)]
    lines = ["function inspect(x: Int) -> Result[Unit, ConsoleError]:"]
    for literal in boundaries:
        for symbol, _ in operations:
            for expr in (f"x {symbol} {literal}", f"{literal} {symbol} x"):
                lines.append(f'    console.write_line(f"{{{expr}}}")?')
    lines.extend(["    val hit = match x:", "        case 200:", "            true",
                  "        case _:", "            false", '    console.write_line(f"{hit}")?',
                  "    return Ok(())", ""])
    expected = []
    for x in boundaries:
        lines.append(f"inspect({x})?")
        for literal in boundaries:
            for _, test in operations:
                expected.extend([test(x, literal), test(literal, x)])
        expected.append(x == 200)
    source.write_text("\n".join(lines) + "\n")
    output = "".join(f"{str(v).lower()}\n" for v in expected).encode()
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        assert run(*cmd) == output

    # Exercise carry, borrow, cancellation and sign changes across limb boundaries.
    offsets = (0, 1, 2**32 - 1, 2**64, 2**128 + 7, 2**257 - 1)
    lines = ["function calc(x: Int) -> Result[Unit, ConsoleError]:"]
    for n in offsets:
        for expr in (f"x + {n}", f"{n} + x", f"x - {n}", f"{n} - x"):
            lines.append(f'    console.write_line(f"{{{expr}}}")?')
    lines.extend(["    var y = x + 1 - 2 + 3", "    y += 4294967295", "    y -= 4294967297",
                  '    console.write_line(f"{y}")?', "    return Ok(())", ""])
    values = []
    for x in sorted({sign * n + delta for n in offsets for sign in (-1, 1) for delta in (-1, 0, 1)}):
        lines.append(f"calc({x})?")
        for n in offsets:
            values.extend((x + n, n + x, x - n, n - x))
        values.append(x)
    source.write_text("\n".join(lines) + "\n")
    output = "".join(f"{n}\n" for n in values).encode()
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        assert run(*cmd) == output

    # Static multiplicative operands, both operand orders and compound updates.
    lines = ["function scale(x: Int) -> Result[Unit, ConsoleError]:"]
    for n in offsets:
        expressions = [f"x * {n}", f"{n} * x"]
        if n:
            expressions.extend([f"x // {n}", f"x % {n}"])
        for expr in expressions:
            lines.append(f'    console.write_line(f"{{{expr}}}")?')
    lines.extend(["    var y = x * 3 // 2 % 11", "    y *= 31", "    y //= 7", "    y %= 13",
                  '    console.write_line(f"{y}")?', "    return Ok(())", ""])
    values = []
    for x in sorted({sign * n + delta for n in offsets for sign in (-1, 1) for delta in (-1, 0, 1)}):
        lines.append(f"scale({x})?")
        for n in offsets:
            values.extend((x * n, n * x))
            if n:
                values.extend((x // n, x % n))
        values.append(x * 3 // 2 % 11 * 31 // 7 % 13)
    source.write_text("\n".join(lines) + "\n")
    output = "".join(f"{n}\n" for n in values).encode()
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        assert run(*cmd) == output

    # Exercise native word arithmetic, promotion and the multi-limb fallback.
    factors = [1, 3, 2**32 - 1, 2**32, 2**32 + 3, 2**63 - 1, 2**63, 2**64 - 1,
               2**64, 2**65 + 1, 2**130 + 13, 2**257 - 1]
    divisors = [sign * n for n in factors for sign in (-1, 1)]
    dividends = [0, *divisors]
    source.write_text(f"""val dividends: List[Int] = {dividends}
val divisors: List[Int] = {divisors}
for x in dividends:
    for y in divisors:
        val product = x * y
        val quotient = x // y
        val remainder = x % y
        console.write_line(f"{{product}} {{quotient}} {{remainder}}")?
""")
    output = "".join(f"{x*y} {x//y} {x%y}\n" for x in dividends for y in divisors).encode()
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        assert run(*cmd) == output

    # For q*divisor - 1 the tentative digit can be one too large even
    # after checking the next limb. Exercise add-back and sign correction.
    base = 1 << 32
    pairs = []
    for d in (base + 1, base**2 - 1, base**2 + 1, 2**95 + 7, 2**96 - 1, 2**257 + 5):
        for q in (base - 1, base, base + 1, base**3 + 1):
            for delta in (-1, 0, 1):
                pairs.extend((sx * (q*d + delta), sy*d) for sx in (-1, 1) for sy in (-1, 1))
    division_rng = random.Random(700)
    for shift in range(32):
        d = (1 << (127-shift)) | division_rng.getrandbits(127-shift)
        pairs.append((division_rng.getrandbits(1024), d))
    xs, ys = zip(*pairs)
    source.write_text(f"""val xs: List[Int] = {list(xs)}
val ys: List[Int] = {list(ys)}
for i in range(0 as UInt[64], xs.length()):
    val x = xs[i]
    val y = ys[i]
    val q = x // y
    val r = x % y
    val r2 = x % y
    val q2 = x // y
    val qr = x // 18446744073709551617
    val rr = x % 18446744073709551617
    console.write_line(f"{{q}} {{r}} {{q2}} {{r2}} {{qr}} {{rr}}")?
""")
    d = 2**64 + 1
    output = "".join(f"{x//y} {x%y} {x//y} {x%y} {x//d} {x%d}\n" for x, y in pairs).encode()
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        assert run(*cmd) == output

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

    # ASCII decimal fields can be read from binary input without requiring
    # a UTF-8 conversion. Every single byte is tested in a live expression.
    source.write_text(r"""const LIMIT: Result[UInt[16], IntegerParseError] = b"65535".parse_int()

function packet(inout calls: Int) -> Bytes:
    assert calls == 0
    calls += 1
    return b"123x"

function limit(inout calls: Int) -> UInt[64]:
    assert calls == 1
    calls += 1
    return 3

@entry
function main():
    assert LIMIT == Ok(65535)
    var calls = 0
    assert packet(inout calls).parse_int::[UInt[8]](max_bytes = limit(inout calls)) == Err(IntegerParseError.TooLong)
    assert calls == 2
    assert b"".parse_int::[Int[8]](0) == Err(IntegerParseError.InvalidSyntax)
    assert b"-0".parse_int::[UInt[1]]() == Ok(0)
    assert b"+00042".parse_int::[UInt[8]](6) == Ok(42)
    assert b"-128".parse_int::[Int[8]]() == Ok(-128)
    assert b"256".parse_int::[Wrapping[UInt[8]]]() == Err(IntegerParseError.OutOfRange)
    assert b"18446744073709551616".parse_int::[UInt[65]]() == Ok(18446744073709551616)
    assert b"18446744073709551616\\xff".parse_int::[UInt[64]]() == Err(IntegerParseError.InvalidSyntax)
    assert b"\\xff".parse_int::[Int[16]](max_bytes = 0) == Err(IntegerParseError.TooLong)
    var all = array.fill(255 as UInt[8], 256)
    for n in range(0 as UInt[8], 255):
        all[n] = n
    for byte in all:
        val field = b"1" + array.fill(byte, 1).to_bytes() + b"2"
        val actual: Result[UInt[16], IntegerParseError] = field.parse_int()
        if byte >= 48 and byte <= 57:
            assert actual == Ok(102 + (byte as UInt[16] - 48) * 10)
        else:
            assert actual == Err(IntegerParseError.InvalidSyntax)
""")
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        assert run(*cmd) == b""

    # Existing explicit extensions still take precedence over the fallback.
    source.write_text("""extend Bytes:
    function parse_int(self: Self) -> Int:
        return 42

@entry
function main():
    assert b"1".parse_int() == 42
""")
    run(cli, "start", source)

    for expression, error in [
        ('"1".parse_int::[Int]()', b"E_TYPE"),
        ('"1".parse_int::[Float[64]]()', b"E_TYPE"),
        ('"1".parse_int::[Int[16]](true)', b"E_TYPE"),
        ('"1".parse_int::[Int[16]](max_digits = 5)', b"E_ARGUMENT"),
        ('"1".parse_int::[Int[16]](1, 2)', b"E_ARGUMENT"),
        ('b"1".parse_int()', b"E_INFER"),
        ('b"1".parse_int::[Float[64]]()', b"E_TYPE"),
        ('b"1".parse_int::[Int[16]](max_digits = 5)', b"E_ARGUMENT"),
        ('b"1".parse_float::[UInt[64]]()', b"E_TYPE"),
    ]:
        source.write_text(f"val parsed = {expression}\nignore parsed\n")
        run(cli, "check", source, error=error)
