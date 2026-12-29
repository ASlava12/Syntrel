"""Compare typed stream decoding with a contiguous, independent wire parser."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
fixtures = Path(__file__).resolve().parent / "fixtures"


def u64(n):
    return n.to_bytes(8, "big")


def header_trace(mode, chunks):
    assert mode == 0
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
    return finish(chunks, total, raw, out, status, decisive)


def finish(chunks, total, raw, out, status, decisive=None):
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


def length_trace(mode, chunks):
    raw = b"".join(chunks)
    total = len(raw)
    magic = b"" if mode == 3 else b"XY"
    width = (3, 8, 0, 0)[mode]
    limit = (4, MAX, 128, MAX)[mode]
    out = bytearray()
    while raw:
        if raw[:len(magic)] != magic[:len(raw)]:
            return finish(chunks, total, raw, out, b"M", 1 if raw[:1] != b"X" else 2)
        if len(raw) < len(magic):
            return finish(chunks, total, raw, out, b"G" + u64(len(raw)) + u64(len(magic)))
        field = raw[len(magic):]
        if width:
            if len(field) < width:
                return finish(chunks, total, raw, out, b"P" + u64(len(field)) + u64(width))
            n = width
            size = int.from_bytes(field[:n], "little" if mode == 0 else "big")
        else:
            bits = 9 if mode == 2 else 64
            groups = (bits + 6) // 7
            for n, octet in enumerate(field[:groups], 1):
                if octet < 128 or n == groups:
                    break
            else:
                return finish(chunks, total, raw, out, b"P" + u64(len(field)) + u64(0))
            size = sum((v & 127) * 128**i for i, v in enumerate(field[:n]))
            # Canonical group count from the decoded integer, independent
            # of the stream decoder's shift and final-byte checks.
            if octet >= 128 or size >= 2**bits or n != max(1, (size.bit_length() + 6) // 7):
                return finish(chunks, total, raw, out, b"I", len(magic) + n)
        used = len(magic) + n
        if size > limit or size + used > MAX:
            return finish(chunks, total, raw, out, b"L", used)
        body = raw[used:]
        if len(body) < size:
            return finish(chunks, total, raw, out, b"B" + u64(len(body)) + u64(size))
        out.extend(b"S" + u64(size) + body[:size])
        raw = body[size:]
    return finish(chunks, total, raw, out, b"E")


def uleb(value):
    out = bytearray()
    while value >= 128:
        out.append(128 | (value % 128))
        value //= 128
    return bytes(out) + bytes([value])


MAX = 2**64 - 1


def length_cases():
    fixed = b"XY\0\0\0"
    short = b"XY\0"
    for mode, raw in (
        (0, fixed * 2), (0, b"XY\x04\0\0XY\0!"), (0, fixed + b"XY\x05\0\0"),
        (0, b"XY\0\0\x01"), (0, b"XZrest"), (1, b"XY" + u64(0)),
        (2, short * 3), (2, short + b"XY\x80\0!"), (2, short + b"XZ!"),
        (2, b"XY\x01xXY\x02yz"), (3, b"\0\x01a\x02bc\0"), (3, b"\x80\0!"),
    ):
        for stop in range(len(raw) + 1):
            for chunks in splits(raw[:stop]):
                yield mode, chunks
    for mode in (1, 3):
        for size in (1, 127, 128, 16383, 16384, 2**63, MAX - 11, MAX - 10, MAX - 9, MAX):
            prefix = b"XY" + u64(size) if mode == 1 else uleb(size)
            for chunks in splits(prefix + b"x!"):
                yield mode, chunks
    for size in (127, 128, 129):
        raw = b"XY" + uleb(size) + bytes(range(size)) + short
        for chunks in splits(raw):
            yield 2, chunks
        for stop in range(len(raw)):
            yield 2, [raw[:stop]]
    # Every last byte at a non-byte-aligned width and at the UInt64 limit.
    for last in range(256):
        for mode, head in ((2, b"XY\x80"), (3, b"\x80" * 9)):
            yield mode, [head, b"", bytes([last]) + b"!"]
            yield mode, [head + bytes([last]), b"!"]


if sys.argv[2:] == ["--length"]:
    fixture = "length_stream.lsyn"
    trace = length_trace
    inputs = length_cases()
else:
    fixture = "header_stream.lsyn"
    trace = header_trace
    inputs = ((0, chunks) for chunks in cases())
samples = list(dict.fromkeys((mode, tuple(chunks)) for mode, chunks in inputs))
data = bytearray()
expected = bytearray()
for mode, chunks in samples:
    data.append(mode)
    data.append(len(chunks))
    for chunk in chunks:
        data.append(len(chunk))
        data.extend(chunk)
    expected.extend(trace(mode, chunks))

with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "stream"
    source = Path(work) / "stream.lsyn"
    source.write_bytes((fixtures / fixture).read_bytes() + (fixtures / "stream_driver.lsyn").read_bytes())
    if trace is header_trace:
        proof = subprocess.check_output([cli, "prove", source, "Label"])
        assert b"frame boundary" in proof and b"arbitrary input bytes" in proof
    subprocess.run([cli, "build", "-O2", source, app], check=True)
    for command in ([app], [cli, "start-jit", source], [cli, "start", source]):
        actual = subprocess.check_output(command, input=data)
        if actual != expected:
            offset = 0
            for mode, chunks in samples:
                want = trace(mode, chunks)
                got = actual[offset:offset + len(want)]
                assert got == want, (command, mode, chunks, want, got)
                offset += len(want)
            raise AssertionError((command, "extra bytes", actual[offset:]))
