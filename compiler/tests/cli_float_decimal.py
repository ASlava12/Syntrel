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
        match raw.parse_float::[Float[{width}]]():
            case Ok(value):
                stdout.write_bytes(value.to_be_bytes())?
            case Err(FloatParseError.InvalidSyntax):
                stdout.write("{"invalid!"[:size]}")?
            case Err(FloatParseError.OutOfRange):
                stdout.write("{"overflow"[:size]}")?
            case Err(_):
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
    source.write_text('''const K: Result[Float[64], FloatParseError] = "1.25".parse_float(max_bytes = 3)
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
var calls = 0
assert field(inout calls).parse_float::[Float[64]](max_bytes = quota(inout calls)) == Err(FloatParseError.TooLong)
assert calls == 2
''')
    subprocess.run([cli, "build", source, app], check=True, timeout=30)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        p = subprocess.run(cmd, capture_output=True, timeout=30)
        assert (p.returncode, p.stdout, p.stderr) == (0, b"", b""), p

    for argument, error in [("length = 1", b"E_ARGUMENT"), ("1, 2", b"E_ARGUMENT"),
                            ("-1", b"E_LITERAL"), ("true", b"E_TYPE")]:
        source.write_text(f'val answer = "1".parse_float::[Float[64]]({argument})\nignore answer\n')
        p = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        assert p.returncode == 1 and error in p.stderr, p
    for malformed in ["1." + "0"*5000 + "_", "1e" + "9"*5000]:
        source.write_text("const BAD: Float[64] = " + malformed + "\n")
        p = subprocess.run([cli, "check", source], capture_output=True, timeout=10)
        assert p.returncode == 1 and b"E_LITERAL" in p.stderr, p.stderr[:300]
