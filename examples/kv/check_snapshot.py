"""Cross-check an AOT snapshot against an independent sorted map and Adler-32."""
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import zlib


def check_invalid(app, dest):
    # Recompute every checksum to isolate structural validation.
    def reject(groups, reason, adjust=None):
        pages, data = [], bytearray()
        for keys in groups:
            block = json.dumps([dict(key=k, value="x") for k in keys]).encode()
            pages.append(dict(first=keys[0] if keys else "", start=len(data),
                              size=len(block), sum=zlib.adler32(block)))
            data.extend(block)
        if adjust:
            adjust(pages)
        body = json.dumps(pages).encode()
        header = f"KVI1:{len(body)}:{zlib.adler32(body)}\n".encode().ljust(64)
        dest.write_bytes(header + body + data + b"KVI1-END\n")
        # Fetch the first key too. An early match must not bypass validation
        # of the rest of the selected page, even with correct checksums.
        for args in (["check"], ["get-many", pages[0]["first"]]):
            result = subprocess.run([app, dest, *args], capture_output=True, timeout=30)
            assert result.returncode == 1 and not result.stdout and reason in result.stderr, result

    full = [f"k{i:03}" for i in range(64)]
    reject([[]], b"invalid page length")
    reject([full + ["z"]], b"invalid page length")
    reject([full[:-1], ["z"]], b"invalid page length")
    reject([["a", "a"]], b"duplicated")
    reject([full[:-1] + [full[-2]]], b"duplicated")
    reject([["b", "a"]], b"out of order")
    reject([full, ["k062"]], b"overlapping page ranges")
    reject([full, ["a"]], b"directory keys out of order")
    reject([full], b"first key differs", lambda pages: pages[0].update(first="other"))
    reject([full], b"invalid page offsets", lambda pages: pages[0].update(size=2**64 - 1))
    reject([full, ["z"]], b"invalid page offsets", lambda pages: pages[1].update(start=1))


def check(app, directory):
    rng = random.Random(590)
    check_invalid(app, directory / "invalid.idx")
    for size in (1, 2, 63, 64, 65, 127, 128, 129, 257, 513):
        source = directory / str(size)
        dest = directory / f"{size}.idx"
        keys = [""] + ["".join(rng.choices('ёßλ字 уxé\n\t"\\💡', k=5)) + str(i)
                       for i in range(size - 1)]
        values = {key: str(i) * 9 + "\n\0" for i, key in enumerate(keys)}
        changes = [dict(op="put", key=k, value=v) for k, v in values.items()]
        rng.shuffle(changes)
        subprocess.run([app, source, "batch"], input=json.dumps(changes).encode(), check=True, timeout=30)
        subprocess.run([app, source, "snapshot", dest], check=True, timeout=30)
        assert subprocess.check_output([app, dest, "check"], timeout=30) == f"{size} keys\n".encode()
        raw = dest.read_bytes()
        magic, length, tag = raw[:64].splitlines()[0].split(b":")
        body = raw[64:64 + int(length)]
        assert magic == b"KVI1" and int(tag) == zlib.adler32(body)
        if size == 1:
            # Even valid numeric spellings must match the canonical header.
            bad = directory / "bad-header.idx"
            for fields in (b"+" + length + b":" + tag, b"0" + length + b":" + tag,
                           length + b":+" + tag, length + b":" + tag + b":\xff",
                           length + b":\x00", b"\xff:" + tag):
                bad.write_bytes((b"KVI1:" + fields + b"\n").ljust(64) + raw[64:])
                result = subprocess.run([app, bad, "check"], capture_output=True, timeout=30)
                assert result.returncode == 1 and b"invalid header" in result.stderr, result
        pages = json.loads(body)
        assert len(pages) == (size + 63) // 64
        items = []
        end = 64 + len(body)
        for page in pages:
            start = 64 + len(body) + page["start"]
            assert start == end
            end = start + page["size"]
            data = raw[start:end]
            assert zlib.adler32(data) == page["sum"]
            rows = json.loads(data)
            assert page["first"] == rows[0]["key"]
            items.extend((kv["key"], kv["value"]) for kv in rows)
        assert raw[end:] == b"KVI1-END\n"
        assert items == sorted(values.items())
        for _ in range(8):
            requested = rng.choices(keys + ["missing", "zz", "x"], k=64)
            out = subprocess.check_output([app, dest, "get-many", *requested], timeout=30)
            assert json.loads(out) == [values.get(k) for k in requested]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        check(Path(sys.argv[1]).resolve(), Path(work))
    print("10 snapshots, 5120 lookups OK")
