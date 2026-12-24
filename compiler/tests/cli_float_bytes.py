"""Cross-check IEEE binary transport, including values that cannot be compared with ==."""
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
rng = random.Random(309)


def literal(data):
    return 'b"' + ''.join(f'\\x{x:02x}' for x in data) + '"'


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    for width, fmt, mantissa in [(32, 'f', 23), (64, 'd', 52)]:
        size = width // 8
        sign = 1 << (width - 1)
        infinity = sign - (1 << mantissa)
        # Zeros, subnormals, normal extremes, infinities, signaling and quiet NaNs.
        patterns = [0, 1, (1 << mantissa) - 1, 1 << mantissa, infinity - 1, infinity,
                    infinity + 7, infinity + (1 << (mantissa - 1)) + 37]
        patterns += [p | sign for p in patterns]
        patterns += [rng.getrandbits(width) for _ in range(96)]
        for order, tag, reverse, prefix in [('little', 'le', 'be', '<'), ('big', 'be', 'le', '>')]:
            values = [p.to_bytes(size, order) for p in patterns]
            (root / 'input.bin').write_bytes(b'!' + b''.join(values))
            expected = b''.join(v[::-1] for v in values)
            typ = f'Float[{width}]'
            number = literal(struct.pack(prefix + fmt, -13.625))
            source = root / 'wire.lang'
            source.write_text(f'''@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val n: {typ} = -13.625
    assert n.to_{tag}_bytes() == {number}
    assert {number}.read_{tag}::[{typ}]() == Some(n)
    assert b"".read_{tag}::[{typ}]() == None
    val data = match files.read_bytes("input.bin"):
        case Ok(raw):
            raw
        case Err(_):
            return Ok(ExitStatus(2))
    assert data.read_{tag}::[{typ}]() == None
    var offset: UInt[64] = 1
    while offset < data.byte_length():
        match data.read_{tag}_at::[{typ}](offset):
            case Some(value):
                stdout.write_bytes(value.to_{reverse}_bytes())?
            case None:
                return Ok(ExitStatus(3))
        offset += {size}
    assert data.read_{tag}_at::[{typ}](offset - 1) == None
    return Ok(ExitStatus(0))
''')
            binary = root / 'wire'
            subprocess.run([cli, 'build', source, binary], cwd=root, check=True, timeout=30)
            for cmd in ([cli, 'start', source], [cli, 'start-jit', source], [binary]):
                result = subprocess.run(cmd, cwd=root, capture_output=True, timeout=20)
                assert result.returncode == 0 and not result.stderr, (cmd, result)
                assert result.stdout == expected, (width, order, cmd, result.stdout.hex())
