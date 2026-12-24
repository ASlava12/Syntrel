"""Differential UTF-8/JSON campaign. Each frame has independent byte offsets."""
import argparse
from collections import Counter
import json
from pathlib import Path
import random
import subprocess
import tempfile


def number(raw):
    return ("number", raw)


def invalid(_):
    raise ValueError()


def members(pairs):
    if len(dict(pairs)) != len(pairs):
        raise Duplicate()
    return ("object", pairs)


class Duplicate(Exception):
    pass


def tree(text):
    item = json.loads(text, parse_int=number, parse_float=number, parse_constant=invalid,
                      object_pairs_hook=members)
    json.dumps(item, ensure_ascii=False).encode()  # reject unpaired surrogate escapes
    return item


def cases(rng, mutations, exhaustive):
    digits = b"1234567890" * 6400
    for prefix in (b"", b"-", b"0.", b"-0.", b"1e+", b"-1.5E-"):
        yield prefix + digits, None
    for prefix in (b"0", b"-0"):
        yield prefix + digits, f"invalid {len(prefix)}"
    for suffix in (b".", b"e", b"E+", b"e-"):
        yield digits + suffix, f"invalid {len(digits) + len(suffix)}"
    pad = b" \t\r\n" * 16000
    yield pad, "invalid 64000"
    yield pad + b"{}" + b" " * 1533, None
    yield b'{"a":1,' + pad + b'"a":2}', "duplicate 64007"
    yield b'["x",' + pad + b'false]', None
    for extra in (b"\x00", b"\x0b", b"\x0c", b"\xc2\xa0", b"\xe2\x80\x83", b"\xef\xbb\xbf"):
        yield b"[]" + pad + extra, "invalid 64002"
    for raw, expected in (
        (b"", "invalid 0"), (b"\xef\xbb\xbf{}", "invalid 0"),
        (b"[]\xff", "utf8 2"), (b"x\xff", "utf8 1"),
        (b'"\xf0\x90\x80', "utf8 1"), (b'"\xed\xa0\x80"', "utf8 1"),
        (b'{"a":1,"\\u0061":2}', "duplicate 7"),
        (b'["\\ud800"]', "invalid 1"), (b'"\x00"', "invalid 0"),
        (b"["*9 + b"]"*9, "depth 8"), (b"["*9 + b"\xfe", "utf8 9"),
        (b"[" + b"0,"*127 + b"0]", "nodes 255"),
    ):
        yield raw, expected
    for raw in (b'{"x":[1,\r\nnull, true]}', b'"\\uDBFF\\uDFFF"', b'[-0,1.00E-01]',
                b'"\\u0000"', b'["\\n","\\/","\\t"]', b'"\\udc00"', b"NaN",
                b"1e9999", b"false", b"\t -12.34e+567 \r\n"):
        yield raw, None
    # Cover legal and illegal lead bytes, every possible second byte on demand.
    for lead in range(256):
        for second in (range(256) if exhaustive else (None,)):
            suffix = b"" if second is None else bytes([second])
            yield b'"' + bytes([lead]) + suffix + b'"', None
    # Truncate scalars at each position around the ASCII fast scan boundary.
    for n in (0, 6, 7, 8, 14, 15, 16, 31):
        for c in ("\u0080", "\u07ff", "\u0800", "\ud7ff", "\ue000", "\uffff",
                  "\U00010000", "\U0010ffff"):
            scalar = c.encode()
            prefix = b'"' + b"x"*n
            yield prefix + scalar + b'"', None
            for cut in range(1, len(scalar)):
                yield prefix + scalar[:cut], f"utf8 {len(prefix)}"
                yield prefix + scalar[:cut] + b'"', f"utf8 {len(prefix)}"
    atoms = ["", "🐈", "é", "車", "\u0301", "\x00", "\r\n", "\\", '"', "\ufeff", "\U0010ffff"]
    for _ in range(mutations):
        text = "".join(rng.choices(atoms, k=rng.randrange(10)))
        obj = rng.choice([text, {text: [True, -3.25, None]}, [text, 2**100], [[], {}]])
        raw = json.dumps(obj, ensure_ascii=rng.choice([True, False])).encode()
        i = rng.randrange(len(raw)+1)
        change = rng.choice([rng.randbytes(rng.randrange(1, 5)), b'\\u', b'\\ud800', b'"', b'\0', b'\n'])
        yield rng.choice([raw, raw[:i], raw[:i]+change+raw[i+rng.randrange(3):]]), None


def check(raw, exact, row):
    if exact is not None:
        assert row == exact, (row, exact)
        return row.split()[0]
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as error:
        assert row == f"utf8 {error.start}", (row, error.start)
        return "utf8"
    try:
        expected = tree(text)
    except (ValueError, Duplicate) as error:
        category = "duplicate" if isinstance(error, Duplicate) else "invalid"
        prefix, _, offset = row.partition(" ")
        assert prefix == category and offset.isdecimal() and int(offset) <= len(raw), row
        return category
    actual = tree(row)
    assert actual == expected, (actual, expected)
    return "valid"


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("cli")
parser.add_argument("--seed", type=int, default=319)
parser.add_argument("--mutations", type=int, default=500)
parser.add_argument("--exhaustive", action="store_true", help="include all 65536 two-byte combinations")
args = parser.parse_args()
fixture = Path(__file__).parent / "fixtures" / "json_document.lang"
options = ["--steps", "100000000"]
inputs = list(cases(random.Random(args.seed), args.mutations, args.exhaustive))
counts = Counter()
with tempfile.TemporaryDirectory() as work:
    binary = Path(work) / "decode"
    path = Path(work) / "frames"
    subprocess.run([args.cli, "build", *options, fixture, binary], check=True, timeout=40)
    for start in range(0, len(inputs), 4096):
        batch = inputs[start:start+4096]
        path.write_bytes(b"".join(len(raw).to_bytes(2, "big")+raw for raw, _ in batch))
        baseline = None
        for cmd in ([binary], [args.cli, "start", *options, fixture], [args.cli, "start-jit", *options, fixture]):
            p = subprocess.run([*cmd, path], capture_output=True, timeout=90)
            rows = p.stdout.decode().split("\n")
            if p.returncode or p.stderr or rows.pop() or len(rows) != len(batch):
                raise AssertionError((cmd, args.seed, start, p.returncode, p.stderr, len(rows), len(batch)))
            for i, ((raw, exact), row) in enumerate(zip(batch, rows)):
                try:
                    category = check(raw, exact, row)
                    if baseline is None:
                        counts[category] += 1
                    elif baseline[i] != row:
                        raise AssertionError(baseline[i])
                except Exception as error:
                    raise AssertionError((cmd, args.seed, start+i, raw, row)) from error
            baseline = rows
print(f"{len(inputs)} frames x 3 modes, seed={args.seed}, {dict(counts)}")
