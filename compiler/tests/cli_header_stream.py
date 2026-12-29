"""Compare typed stream decoding with a contiguous, independent wire parser."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).parent / "fixtures/header_stream.lsyn"


def u64(n):
    return n.to_bytes(8, "big")


def trace(chunks):
    raw = b"".join(chunks)
    total = len(raw)
    decisive = None
    out = bytearray()
    while raw:
        if raw[:2] != b"XY"[:len(raw)]:
            decisive = 1 if raw[0] != 88 else 2
            status = b"M"
            break
        if len(raw) < 3:
            status = b"H" + u64(len(raw))
            break
        end = 3 + raw[2]
        if end <= min(136, len(raw)):
            try:
                raw[3:end].decode("utf8")
            except UnicodeDecodeError as error:
                decisive = end
                status = b"U" + u64(3 + error.start)
                break
        if end + 2 > min(136, len(raw)):
            if len(raw) >= 136:
                decisive = 136
                status = b"L"
            else:
                status = b"H" + u64(len(raw))
            break
        size = int.from_bytes(raw[end:end + 2], "little")
        if size > 4:
            decisive = end + 2
            status = b"L"
            break
        body = raw[end + 2:]
        if len(body) < size:
            status = b"B" + u64(len(body)) + u64(size)
            break
        out.extend(b"S" + u64(raw[2]) + raw[3:end] + size.to_bytes(2, "big") + body[:size])
        raw = body[size:]
    else:
        status = b"E"
    # Errors require only the chunk containing the decisive byte.
    # At EOF a final read is needed, even for an empty stream.
    calls = len(chunks) + 1
    if decisive is not None:
        consumed = total - len(raw)
        available = 0
        for calls, chunk in enumerate(chunks, 1):
            available += len(chunk)
            if available >= consumed + decisive:
                raw = raw[:available - consumed]
                break
        else:
            raise AssertionError("unreachable error")
    return out + status + u64(calls) + u64(len(raw)) + raw


def frame(name, body=b""):
    return b"XY" + bytes([len(name)]) + name + len(body).to_bytes(2, "little") + body


def splits(raw):
    if len(raw) <= 11:
        # Every subset of internal boundaries, including the empty subset.
        for mask in range(1 << max(0, len(raw) - 1)):
            cuts = [0] + [i for i in range(1, len(raw)) if mask & (1 << (i - 1))] + [len(raw)]
            yield [raw[a:b] for a, b in zip(cuts, cuts[1:])]
    else:
        yield [raw]
        yield [raw[i:i + 1] for i in range(len(raw))]
        for i in range(1, len(raw)):
            yield [raw[:i], b"", raw[i:]]


def cases():
    empty = frame(b"")
    short = frame("я".encode(), b"XY\0\xff")
    for raw in (short, empty * 2, empty + b"XZ!", empty + b"XY\x01\xff",
                b"Z", b"XY\x03a\xff!", b"XY\x00\x00\x01", frame(b"", b"12345")):
        for i in range(len(raw) + 1):
            yield from splits(raw[:i])
    # Exercise both sides of the 64-byte probe, the header cap and a
    # large-to-small transition with the next signature inside the body.
    for n in (58, 59, 60, 123, 124, 131, 132, 133, 134):
        raw = frame(b"a" * n, b"XY") + short + empty
        yield from splits(raw)
        for i in range(len(raw)):
            yield [raw[:i]]
    rng = random.Random(1019)
    for _ in range(100):
        raw = b"".join(frame(b"x" * rng.randrange(9), bytes(rng.randrange(256)
                       for _ in range(rng.randrange(5)))) for _ in range(8))
        cuts = [0] + sorted(rng.randrange(len(raw) + 1) for _ in range(25)) + [len(raw)]
        yield [raw[a:b] for a, b in zip(cuts, cuts[1:])]


samples = list(dict.fromkeys(map(tuple, cases())))
data = bytearray()
expected = bytearray()
for chunks in samples:
    data.append(len(chunks))
    for chunk in chunks:
        data.append(len(chunk))
        data.extend(chunk)
    expected.extend(trace(chunks))

with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "stream"
    proof = subprocess.check_output([cli, "prove", source, "Label"])
    assert b"frame boundary" in proof and b"arbitrary input bytes" in proof
    subprocess.run([cli, "build", "-O2", source, app], check=True)
    for command in ([app], [cli, "start-jit", source], [cli, "start", source]):
        actual = subprocess.check_output(command, input=data)
        if actual != expected:
            offset = 0
            for chunks in samples:
                want = trace(chunks)
                got = actual[offset:offset + len(want)]
                assert got == want, (command, chunks, want, got)
                offset += len(want)
            raise AssertionError((command, "extra bytes", actual[offset:]))
