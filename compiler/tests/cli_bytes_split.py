"""Binary field iteration, checked against independent split directions."""
from pathlib import Path
import itertools
import subprocess
import sys
import tempfile
import zlib

cli = Path(sys.argv[1]).resolve()


def literal(data):
    return 'b"' + ''.join(f'\\x{b:02x}' for b in data) + '"'


def fields(items):
    return "[" + ", ".join(map(literal, items)) + "]"


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    src, app = root / "fields.lsyn", root / "app"
    (root / "std").mkdir()
    (root / "std/bytes.lsyn").write_text("invalid local replacement")

    def exercise(program, *flags):
        src.write_text(program)
        for mode in ("start", "start-jit", "build"):
            command = [cli, mode, *flags, src]
            if mode == "build":
                command.append(app)
            subprocess.run(command, check=True, timeout=40)
        subprocess.run([app], check=True, timeout=20)

    program = [r'''from std import bytes, list, iter
from std.bytes import rsplit as reverse

function verify(data: Bytes, sep: Bytes, forward: List[Bytes], backward: List[Bytes], left: List[Bytes], right: List[Bytes]):
    assert list.collect(bytes.split(data, sep)) == forward
    assert list.collect(reverse(data, sep)) == backward
    assert list.collect(bytes.split_n(data, sep, 1)) == [data]
    assert list.collect(bytes.rsplit_n(data, sep, 1)) == [data]
    assert list.collect(bytes.split_n(data, sep, 2)) == left
    assert list.collect(bytes.rsplit_n(data, sep, 2)) == right

@entry
function main():
    val limited: bytes.SplitN = bytes.rsplit_n(b":a:b:", b":", count = 3)
    if case Some((item, rest)) = limited.next():
        assert item.is_empty()
        assert list.collect(rest) == [b"b", b":a"]
        assert list.collect(rest) == [b"b", b":a"]
    else:
        assert false
    assert list.collect(bytes.split_n(b"", b"", 0)).is_empty()
    assert list.collect(bytes.rsplit_n(b"x", b":", 0)).is_empty()
    assert list.collect(bytes.split_n(b":a:", b":", ~0)) == [b"", b"a", b""]
    val fields = bytes.split(b"a\x00b\x00", b"\x00")
    assert list.collect(iter.limit(fields, 1)) == [b"a"]
    assert list.collect(fields) == [b"a", b"b", b""]
    if case Some((head, rest)) = fields.next():
        assert head == b"a"
        assert list.collect(rest) == [b"b", b""]
        assert list.collect(rest) == [b"b", b""]
    else:
        assert false
    val tail = reverse(b":x", b":")
    if case Some((item, rest)) = tail.next():
        assert item == b"x"
        if case Some((empty, done)) = rest.next():
            assert empty.is_empty()
            assert done.next() == None
        else:
            assert false
    else:
        assert false
''']
    samples = [b"", b":", b"::", b":a::b:", b"aaa", b"ababa", b"\xff\0\xff\0\xff",
               b"\xc3\xa9", b"\x00\x80", b"xyz", b"\r\n\r\n"]
    patterns = [b"", b":", b"aa", b"aba", b"\xff\0\xff", b"\x00", b"\xa9", b"\r\n", b"longer"]
    for data, sep in itertools.product(samples, patterns):
        left = data.split(sep) if sep else [data]
        right = data.rsplit(sep)[::-1] if sep else [data]
        head = data.split(sep, 1) if sep else [data]
        tail = data.rsplit(sep, 1)[::-1] if sep else [data]
        program.append(f"    verify({literal(data)}, {literal(sep)}, {fields(left)}, {fields(right)}, "
                       f"{fields(head)}, {fields(tail)})")
    exercise("\n".join(program))

    # A full traversal would exceed both the step budget and a one-element list.
    exercise(r'''from std import bytes
@entry
function main():
    var middle = b":"
    for i in range(0, 16):
        middle = middle + middle
    val data = b"L" + middle + b"R"
    var seen = 0
    for field in bytes.split(data, b":"):
        assert field == b"L"
        seen += 1
        break
    for field in bytes.rsplit(data, b":"):
        assert field == b"R"
        seen += 1
        break
    for field in bytes.split_n(data, b":", 1):
        assert field == data
        seen += 1
    for field in bytes.rsplit_n(data, b":", 1):
        assert field == data
        seen += 1
    assert seen == 4
''', "--list-elements", "1", "--steps", "2000")

    # Independent reference, including the deferred reduction boundary,
    # binary bytes, an empty update and two copies of a partial checksum.
    payload = b"\xff" * 131072
    check = zlib.adler32
    exercise(f'''from std.bytes import Adler32, adler32
@entry
function main():
    assert adler32(b"") == 1
    assert adler32(b"Wikipedia") == 300286872
    var data = b"\\xff"
    for i in range(0, 17):
        data = data + data
    assert adler32(data[:65535]) == {check(payload[:65535])}
    assert adler32(data[:65536]) == {check(payload[:65536])}
    assert adler32(data[:65537]) == {check(payload[:65537])}
    assert adler32(data) == {check(payload)}
    var first = Adler32()
    first.update(b"\\x00abc")
    first.update(b"")
    assert first.value() == {check(bytes([0])+b"abc")}
    var second = first
    first.update(data[:19])
    first.update(data[19:])
    second.update(b"other")
    assert first.value() == {check(bytes([0])+b"abc"+payload)}
    assert second.value() == {check(bytes([0])+b"abcother")}
''')
