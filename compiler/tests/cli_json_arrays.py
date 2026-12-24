"""Differential string-array decoding and encoding. Optional second argument is a seed."""
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile


def corpus(rng):
    for line in ('', ' ', '[]', ' [ ]\t', '["","猫","猫"]', '[null]', '[1]', '[{}]',
                 '[true]', '[["x"]]', '{}', '["a",]', '[,]', '["a" "b"]', '["a"][]',
                 '["\\uD800"]', '["\\uDC00"]', '["\\uDBFF\\uDFFF"]', '["\\x00"]',
                 '["\\u0000"]', '["\\uD800\\u0000"]', '["\\uD83C\\uDF33"]'):
        yield line
    for count in (63, 64, 65):
        yield json.dumps([""] * count)
    for count in (127, 128, 129, 256):
        yield json.dumps(["\n" * count, "🐈" * count + "\t", "\0" * count])
    atoms = ['a', ' ', '"', '\\', '/', '\0', '\t', '\n', '猫', '\u0301', 'é', '🌳', '\U0010ffff']
    changes = ['[', ']', '"', '\\', ',', '0', ' ', '💎', '\x00', '\t', '\\u', '\\ud800']
    for _ in range(80):
        values = [''.join(rng.choices(atoms, k=rng.randrange(9))) for _ in range(rng.randrange(6))]
        line = json.dumps(values, ensure_ascii=rng.choice([True, False]))
        yield line
        at = rng.randrange(len(line))
        yield line[:at]
        yield line[:at] + rng.choice(changes) + line[at:]
        yield line[:at] + line[at + 1:]


def reference(line):
    try:
        value = json.loads(line)
        if isinstance(value, list) and all(isinstance(s, str) for s in value):
            for item in value:
                item.encode('utf-8')  # Python also accepts isolated surrogate escapes.
            return value if len(value) <= 64 else "limit 64"
    except (ValueError, UnicodeError):
        pass
    return "invalid"


def run(cmd, lines, seed):
    data = ("\n".join(lines) + "\n").encode()
    p = subprocess.run(cmd, input=data, capture_output=True, timeout=40)
    rows = p.stdout.split(b"\n")
    if p.returncode or p.stderr or rows[-1] or len(rows) != len(lines) + 1:
        raise AssertionError((cmd, seed, p.returncode, p.stderr, len(rows), len(lines)))
    offsets = {'': 0, ' ': 1, '["a",]': 5, '["a" "b"]': 5, '["a"][]': 5, '["\\uD800"]': 1}
    for index, (line, row) in enumerate(zip(lines, rows)):
        expected = reference(line)
        if expected == 'invalid':
            prefix, _, position = row.partition(b" ")
            ok = prefix == b"invalid" and position.isdigit() and int(position) <= len(line.encode())
            if line in offsets:
                ok = ok and int(position) == offsets[line]
        elif expected == 'limit 64':
            ok = row == b"limit 64"
        else:
            try:
                ok = json.loads(row.decode()) == expected
            except ValueError:
                ok = False
        if not ok:
            raise AssertionError((cmd, seed, index, line, expected, row))
    return p.stdout


cli = sys.argv[1]
seed = int(sys.argv[2]) if len(sys.argv) > 2 else 301
source = Path(__file__).parent / "fixtures" / "json_arrays.lang"
lines = list(corpus(random.Random(seed)))
options = ["--steps", "100000000"]
with tempfile.TemporaryDirectory() as work:
    binary = Path(work) / "arrays"
    subprocess.run([cli, "build", *options, source, binary], check=True, timeout=40)
    outputs = [run(cmd, lines, seed) for cmd in (
        [cli, "start", *options, source], [cli, "start-jit", *options, source], [binary])]
    assert outputs[0] == outputs[1] == outputs[2], seed
    print(f"{len(lines)} cases x 3 modes, seed={seed}")
