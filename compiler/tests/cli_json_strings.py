"""Check every Unicode scalar through escaped JSON input and exact UTF-8 output."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def quoted(text):
    # new-lang emits lowercase Unicode escapes even for named control escapes.
    table = {i: f"\\u{i:04x}" for i in range(32)}
    table.update({34: '\\"', 92: '\\\\'})
    return b'"' + text.translate(table).encode() + b'"'


def samples():
    for start in range(0, 0x110000, 4096):
        text = "".join(chr(i) for i in range(start, start + 4096) if not 0xd800 <= i < 0xe000)
        wire = json.dumps(text, ensure_ascii=True).encode()
        yield wire, quoted(text)
    for code in range(0xd800, 0xe000):
        yield f'["\\u{code:04X}"]'.encode(), b"invalid 1"
    for escape in (br"\n", br"\u0041", br"\ud83d\udca1", br"\\", br"\/", br'\"',
                   "Ира".encode() + br"\u0000", br"\b\f\r\t"):
        body = escape * (65533 // len(escape))
        wire = b'"' + body + b'"'
        yield wire, quoted(json.loads(wire))
    pair = br"\ud800\udc00"
    for end in range(1, len(pair)):
        yield b'{"a":"' + pair[:end] + b'"}', b"invalid 5"
    for bad in (br"\uD800\uD800", br"\uDFFF\uDC00", br"\uDBFF\uE000", br"\uD800\uDBFF",
                br"\uD800\uZZZZ", b"\x00", b"\x1f", b"\\x00", b"\\U0000"):
        yield b'["' + br"\u0030" * 10000 + bad + b'"]', b"invalid 1"
    yield b'{"' + "💡".encode() + br'":1,"\ud83d\udca1":2}', b"duplicate 10"


def check(batch):
    path.write_bytes(b"".join(len(raw).to_bytes(2, "big") + raw for raw, _ in batch))
    for cmd in commands:
        p = subprocess.run([*cmd, path], capture_output=True, timeout=60)
        rows = p.stdout.split(b"\n")
        if p.returncode or p.stderr or rows.pop() or len(rows) != len(batch):
            raise AssertionError((cmd, p.returncode, p.stderr[:512], len(rows), len(batch)))
        for (raw, expected), actual in zip(batch, rows):
            if actual != expected:
                raise AssertionError((cmd, raw[:64], actual[:64], expected[:64]))


cli = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve().parent / "fixtures/json_document.lang"
with tempfile.TemporaryDirectory() as work:
    path = Path(work) / "frames"
    commands = [[cli, mode, source] for mode in ("start", "start-jit")]
    for level in ("-O0", "-O2"):
        app = Path(work) / level
        subprocess.run([cli, "build", level, source, app], check=True, timeout=60)
        commands.append([app])
    batch = []
    size = 0
    count = 0
    for raw, expected in samples():
        if size + len(raw) + 2 > 2**21 or len(batch) == 256:
            check(batch)
            batch = []
            size = 0
        batch.append((raw, expected))
        size += len(raw) + 2
        count += 1
    if batch:
        check(batch)
    # Quote expansion changes each two-byte escape to six bytes. The input
    # fits both cases. Keep argv short so the path itself fits the budget.
    options = ["--blob-bytes", "62"]
    limited = [[cli, mode, *options, source] for mode in ("start", "start-jit")]
    app = Path(work) / "limited"
    subprocess.run([cli, "build", "-O2", *options, source, app], check=True, timeout=60)
    limited.append([app])
    for n in (10, 11):
        raw = b'"' + br"\n" * n + b'"'
        path.write_bytes(len(raw).to_bytes(2, "big") + raw)
        for cmd in limited:
            p = subprocess.run([*cmd, path.name], cwd=work, capture_output=True, timeout=30)
            if n == 10:
                assert not p.returncode and not p.stderr and p.stdout == quoted("\n" * n) + b"\n", p
            else:
                assert p.returncode == 1 and not p.stdout and b"E_LIMIT" in p.stderr, p
    print(f"{count} frames x {len(commands)} modes, 1112064 scalars, 2048 isolated surrogates")
