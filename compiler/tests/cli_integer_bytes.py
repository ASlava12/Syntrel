"""Check integer wire formats against Python, including non-byte-aligned widths."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = sys.argv[1]
rng = random.Random(307)


def literal(data):
    return 'b"' + ''.join(f'\\x{x:02x}' for x in data) + '"'


def check_width(width, signed):
    size = (width + 7) // 8
    typ = f"{'Int' if signed else 'UInt'}[{width}]"
    low = -(1 << (width - 1)) if signed else 0
    high = (1 << (width - signed)) - 1
    lines = []
    for order, tag in [('little', 'le'), ('big', 'be')]:
        for index, n in enumerate(sorted({low, high, rng.randint(low, high)})):
            raw = n.to_bytes(size, order, signed=signed)
            data = literal(raw)
            packet = literal(b'abc' + raw + b'!')
            name = f'v_{tag}_{index}'
            lines += [f'val {name}: {typ} = {n}',
                      f'assert f"{{{name}}}" == "{n}"',
                      f'assert {name}.to_{tag}_bytes() == {data}',
                      f'assert {data}.read_{tag}::[{typ}]() == Some({name})',
                      f'assert {packet}.read_{tag}_at::[{typ}](3) == Some({name})']
        invalid = [bytes(size - 1), bytes(size + 1)]
        if width % 8:
            invalid.append((high + 1).to_bytes(size, order))
            if signed:
                invalid.append((low - 1).to_bytes(size, order, signed=True))
        for data in invalid:
            lines.append(f'assert {literal(data)}.read_{tag}::[{typ}]() == None')
            if len(data) <= size:
                packet = literal(b'!' + data)
                lines.append(f'assert {packet}.read_{tag}_at::[{typ}](1) == None')
    return lines


with tempfile.TemporaryDirectory() as work:
    source = Path(work) / 'wire.lsyn'
    binary = Path(work) / 'wire'

    def execute():
        for cmd in ([cli, 'start', source], [cli, 'start-jit', source],
                    [cli, 'build', source, binary], [binary]):
            subprocess.run(cmd, check=True, timeout=30)

    # Fields whose width is supplied by the containing protocol, including
    # zero encoded as an empty sequence and nonminimal zero-padded input.
    program = ['from std import bytes', '@entry', 'function main():',
               '    assert bytes.decode_uint_be(b"", 0) == Some(0)',
               '    assert bytes.decode_uint_be(b"123456789", 9) == None']
    for size in range(9):
        low = 1 << (8 * (size - 1)) if size else 0
        high = (1 << (8 * size)) - 1
        for n in sorted({low, high, (low + high) // 2}):
            raw = literal(n.to_bytes(size, 'big'))
            padded = literal(n.to_bytes(8, 'big'))
            program += [f'    assert bytes.encode_uint_be({n}) == {raw}',
                        f'    assert bytes.decode_uint_be({raw}, {size}) == Some({n})',
                        f'    assert bytes.decode_uint_be({padded}) == Some({n})']
            if size:
                program.append(f'    assert bytes.decode_uint_be({raw}, {size - 1}) == None')
    source.write_text('\n'.join(program) + '\n')
    execute()

    for widths in [(1, 7, 8, 9), (12, 16, 24, 32), (63, 64, 65), (128, 129, 257)]:
        program = ['@entry', 'function main():']
        for width in widths:
            for signed in (False, True):
                name = ('s' if signed else 'u') + str(width)
                program.insert(2, f'    {name}()')
                program.append(f'function {name}():')
                program.extend('    ' + line for line in check_width(width, signed))
        source.write_text('\n'.join(program) + '\n')
        execute()

    source.write_text(r'''@entry
function main():
    val x4096: Int[4096] = -12345
    assert x4096.to_be_bytes().read_be::[Int[4096]]() == Some(x4096)
    assert x4096.to_le_bytes().read_le::[Int[4096]]() == Some(x4096)
    val x4095: Int[4095] = -12345
    assert x4095.to_be_bytes().read_be::[Int[4095]]() == Some(x4095)
    assert x4095.to_le_bytes().read_le::[Int[4095]]() == Some(x4095)
    val x4087: Int[4087] = -12345
    assert x4087.to_be_bytes().read_be::[Int[4087]]() == Some(x4087)
    assert x4087.to_le_bytes().read_le::[Int[4087]]() == Some(x4087)
    val x: Wrapping[UInt[12]] = 4095
    assert x.to_be_bytes() == b"\x0f\xff"
    assert x.to_be_bytes().read_be::[Wrapping[UInt[12]]]() == Some(x)
''')
    execute()

    source.write_text(r'''function packet(inout calls: Int) -> Bytes:
    assert calls == 0
    calls += 1
    return b"\x01\x1f\x90\x04\x00"
function position(inout calls: Int) -> UInt[64]:
    assert calls == 1
    calls += 1
    return 1
@entry
function main():
    var calls = 0
    val port: UInt[16] = 8080
    assert packet(inout calls).read_be_at::[UInt[16]](position(inout calls)) == Some(port)
    assert calls == 2
    val data = b"\x01\x1f\x90\x04\x00"
    val count: UInt[16] = 4
    val first: UInt[8] = 1
    assert data.read_le_at::[UInt[16]](3) == Some(count)
    assert data.read_le_at::[UInt[8]](0) == Some(first)
    assert data.read_le::[UInt[8]]() == None
    assert data.read_le_at::[UInt[16]](4) == None
    assert data.read_le_at::[UInt[16]](5) == None
    assert data.read_le_at::[UInt[16]](18446744073709551615) == None
    assert b"".read_be_at::[Int[9]](18446744073709551615) == None
''')
    execute()

    for receiver, method in [('Bytes', 'read_be'), ('Int[12]', 'to_le_bytes'),
                             ('List[Int]', 'to_array'), ('Array[UInt[8], 2]', 'to_bytes')]:
        source.write_text(f'extend {receiver}:\n    function {method}(self: Self) -> Int:\n        return 0\n')
        result = subprocess.run([cli, 'check', source], capture_output=True, text=True, timeout=10)
        assert result.returncode == 1 and 'E_INTERFACE' in result.stderr, (receiver, method, result)

    for expr, code in [('b"".read_be_at::[Int[9]]()', 'E_ARGUMENT'),
                       ('b"".read_le_at::[Int[9]](true)', 'E_TYPE'),
                       ('b"".read_le_at::[Int[9]](-1)', 'E_LITERAL'),
                       ('b"".read_be_at::[Int](0)', 'E_TYPE'),
                       ('b"".read_le()', 'E_INFER'), ('b"".read_be::[Int]()', 'E_TYPE'),
                       ('b"".read_le::[Bool]()', 'E_TYPE'), ('b"".read_be::[Int[9]](0)', 'E_ARGUMENT'),
                       ('(1 as UInt[8]).to_be_bytes(1)', 'E_ARGUMENT'), ('(1).to_le_bytes()', 'E_NAME')]:
        source.write_text(f'function bad():\n    ignore {expr}\n')
        result = subprocess.run([cli, 'check', source], capture_output=True, text=True, timeout=10)
        assert result.returncode == 1 and code in result.stderr, (expr, result)
