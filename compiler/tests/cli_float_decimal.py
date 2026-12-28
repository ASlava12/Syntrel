"""Long decimal inputs, exact ties and adjacent values in both IEEE formats."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def midpoint(odd, power):
    # odd / 2**power has this exact finite decimal expansion.
    digits = str(odd * 5**power).zfill(power + 1)
    return digits[:-power] + "." + digits[-power:]


def cases(fraction, bias):
    one = bias << fraction
    sign = (2 * bias + 2) << fraction
    gap = "0" * 5000
    yield "1" + gap + "e-5_000", one
    yield "0." + gap + "1e+5001", one
    yield "1e" + gap + "0", one
    yield "-0." + gap + "e" + "9" * 5000, sign
    yield "-1e-" + "9" * 5000, sign
    yield "1." + "0_" * 4100 + "0", one
    for odd, power, lower in [(1, bias + fraction, 0), (3, bias + fraction, 1),
                              ((2 << fraction) - 1, bias + fraction, (1 << fraction) - 1),
                              ((2 << fraction) + 1, fraction + 1, one),
                              ((2 << fraction) + 3, fraction + 1, one + 1)]:
        exact = midpoint(odd, power)
        below = exact[:-1] + str(int(exact[-1])-1) + "9" * 5000
        for spelling, expected in [(below, lower), (exact + gap, lower + (lower & 1)),
                                   (exact + gap + "1", lower + 1)]:
            yield spelling, expected
            yield "-" + spelling, expected | sign


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    source = root / "decimal.lsyn"
    app = root / "decimal"
    for width, fraction, bias in [(32, 23, 127), (64, 52, 1023)]:
        size = width // 8
        values = list(cases(fraction, bias))
        strings = [s for s, _ in values]
        # The overflow midpoint is an exact integer. The number just below
        # it rounds to the largest finite value.
        boundary = (1 << (bias+1)) - (1 << (bias-fraction-1))
        strings.append(str(boundary-1) + "." + "9"*5000)
        expected = [n.to_bytes(size, "big") for _, n in values]
        expected.append((((2*bias+1) << fraction)-1).to_bytes(size, "big"))
        for raw, reason in [(str(boundary) + "." + "0"*5000, "overflow"),
                            ("1e" + "9"*5000, "overflow"),
                            ("9"*4097, "overflow"), ("1." + "0"*5000 + "_", "invalid!"),
                            ("0e" + "9"*5000 + "x", "invalid!"),
                            ("0." + "0"*5000 + "\x00", "invalid!")]:
            strings.append(raw)
            expected.append(reason.encode()[:size])

        # Compile the same strings as literals and exercise the runtime
        # conversion independently through both stdin and JSON binding.
        program = ["from std import json"]
        for i, (spelling, _) in enumerate(values):
            program.append(f"const N{i}: Float[{width}] = {spelling}")
        program += ["@entry", "function main() -> Result[ExitStatus, ConsoleError]:"]
        for i in range(len(values)):
            program.append(f"    stdout.write_bytes(N{i}.to_be_bytes())?")
        program.append(f'''    for row in stdin.lines():
        val raw = match row:
            case Ok(line):
                line
            case Err(_):
                return Ok(ExitStatus(1))
        val binary: Result[Float[{width}], FloatParseError] = raw.encode_utf8().parse_float()
        match raw.parse_float::[Float[{width}]]():
            case Ok(value):
                assert binary.map(n => n.to_be_bytes()) == Ok(value.to_be_bytes())
                stdout.write_bytes(value.to_be_bytes())?
            case Err(FloatParseError.InvalidSyntax):
                assert binary == Err(FloatParseError.InvalidSyntax)
                stdout.write("{"invalid!"[:size]}")?
            case Err(FloatParseError.OutOfRange):
                assert binary == Err(FloatParseError.OutOfRange)
                stdout.write("{"overflow"[:size]}")?
            case Err(_):
                assert binary == Err(FloatParseError.TooLong)
                return Ok(ExitStatus(2))
    assert json.deserialize::[Float[{width}]]("0.{'0'*5000}1e5001") == Ok(1.0)
    return Ok(ExitStatus(0))
''')
        source.write_text("\n".join(program))
        subprocess.run([cli, "build", source, app], check=True, timeout=60)
        payload = ("\n".join(strings)+"\n").encode()
        oracle = expected[:len(values)] + expected
        for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
            p = subprocess.run(cmd, input=payload, capture_output=True, timeout=30)
            assert p.returncode == 0 and not p.stderr, (cmd, p.stderr[:300])
            assert len(p.stdout) == size * len(oracle), (cmd, len(p.stdout))
            for i, bits in enumerate(oracle):
                actual = p.stdout[i*size:(i+1)*size]
                assert actual == bits, (cmd, width, i, actual.hex(), bits.hex())

    # Byte quotas are optional. The limit is checked before interpreting
    # the spelling, after evaluating the receiver and quota in order.
    source.write_text(r'''const K: Result[Float[64], FloatParseError] = "1.25".parse_float(max_bytes = 3)
const MEASURE: Result[Float[32], FloatParseError] = b"-1.25e+1".parse_float()
assert MEASURE == Ok(-12.5)
assert b"1_024.5".parse_float::[Float[64]](7) == Ok(1024.5)
assert b"-0.0".parse_float::[Float[32]]().map(n => n.to_be_bytes()) == Ok(b"\x80\x00\x00\x00")
assert b"nan".parse_float::[Float[32]]().map(n => n.to_be_bytes()) == Ok(b"\x7f\xc0\x00\x00")
assert b"-inf".parse_float::[Float[64]]().map(n => n.to_be_bytes()) == Ok(b"\xff\xf0\x00\x00\x00\x00\x00\x00")
for bad in [b"", b" ", b"1\x00", b"\xff", b"1e\x80", b"1.0\xff", b"\xc3\xa9", b"1,2", b"1."]:
    assert bad.parse_float::[Float[64]]() == Err(FloatParseError.InvalidSyntax)
assert b"1\xff".parse_float::[Float[64]](max_bytes = 1) == Err(FloatParseError.TooLong)
var all = array.fill(255 as UInt[8], 256)
for n in range(0 as UInt[8], 255):
    all[n] = n
for byte in all:
    val field = b"1.2" + array.fill(byte, 1).to_bytes()
    if byte >= 48 and byte <= 57:
        assert field.parse_float::[Float[64]]().is_ok()
    else:
        assert field.parse_float::[Float[64]]() == Err(FloatParseError.InvalidSyntax)
assert K == Err(FloatParseError.TooLong)
assert "+1.2".parse_float::[Float[32]](4) == Ok(1.2)
assert "é".parse_float::[Float[64]](max_bytes = 1) == Err(FloatParseError.TooLong)
assert "é".parse_float::[Float[64]](max_bytes = 2) == Err(FloatParseError.InvalidSyntax)
assert "0".parse_float::[Float[32]](0) == Err(FloatParseError.TooLong)
assert "".parse_float::[Float[64]](0) == Err(FloatParseError.InvalidSyntax)
function field(inout calls: Int) -> Text:
    calls += 1
    return "1.25"
function quota(inout calls: Int) -> UInt[64]:
    assert calls == 1
    calls += 1
    return 3
function byte_field(inout calls: Int) -> Bytes:
    assert calls == 0
    calls += 1
    return b"1.25"
var calls = 0
assert byte_field(inout calls).parse_float::[Float[32]](max_bytes = quota(inout calls)) == Err(FloatParseError.TooLong)
assert calls == 2
calls = 0
assert field(inout calls).parse_float::[Float[64]](max_bytes = quota(inout calls)) == Err(FloatParseError.TooLong)
assert calls == 2
''')
    subprocess.run([cli, "build", source, app], check=True, timeout=30)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        p = subprocess.run(cmd, capture_output=True, timeout=30)
        assert (p.returncode, p.stdout, p.stderr) == (0, b"", b""), p

    source.write_text("""extend Bytes:
    function parse_float(self: Self) -> Float[64]:
        return 2.5

@entry
function main():
    assert b"1".parse_float() == 2.5
""")
    subprocess.run([cli, "start", source], check=True, timeout=30)

    for expr, error in [('b"1".parse_float()', b"E_INFER"),
                        ('b"1".parse_float::[Float[64]](length = 1)', b"E_ARGUMENT"),
                        ('b"1".parse_float::[Float[64]](true)', b"E_TYPE")]:
        source.write_text(f'val answer = {expr}\nignore answer\n')
        p = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        assert p.returncode == 1 and error in p.stderr, p

    for argument, error in [("length = 1", b"E_ARGUMENT"), ("1, 2", b"E_ARGUMENT"),
                            ("-1", b"E_LITERAL"), ("true", b"E_TYPE")]:
        source.write_text(f'val answer = "1".parse_float::[Float[64]]({argument})\nignore answer\n')
        p = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        assert p.returncode == 1 and error in p.stderr, p
    for malformed in ["1." + "0"*5000 + "_", "1e" + "9"*5000]:
        source.write_text("const BAD: Float[64] = " + malformed + "\n")
        p = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        assert p.returncode == 1 and b"E_LITERAL" in p.stderr, p.stderr[:300]
