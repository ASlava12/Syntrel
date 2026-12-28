"""Verify the Android API note and static executable ABI without a target SDK."""
from pathlib import Path
import struct
import sys


def check(target, path):
    bits, machine = {"android-386": (32, 3), "android-x64": (64, 62),
                     "android-arm": (32, 40), "android-arm64": (64, 183)}[target]
    data = path.read_bytes()
    assert data[:6] == b"\x7fELF" + bytes([bits // 32, 1]), path
    assert struct.unpack_from("<HH", data, 16) == (2, machine), path
    wide = bits == 64
    start, = struct.unpack_from("<Q" if wide else "<I", data, 32 if wide else 28)
    stride, count = struct.unpack_from("<HH", data, 54 if wide else 42)
    api = None
    for i in range(count):
        pos = start + i * stride
        kind, = struct.unpack_from("<I", data, pos)
        assert kind not in (2, 3), path  # No PT_DYNAMIC or PT_INTERP.
        if kind != 4:  # PT_NOTE
            continue
        off, size = struct.unpack_from("<Q16xQ" if wide else "<I8xI", data, pos + (8 if wide else 4))
        end = off + size
        while off + 12 <= end:
            namesz, descsz, tag = struct.unpack_from("<III", data, off)
            off += 12
            name = data[off:off + namesz]
            off += (namesz + 3) & ~3
            if name == b"Android\0" and tag == 1:
                assert descsz >= 4 and off + descsz <= end, path
                api, = struct.unpack_from("<I", data, off)
            off += (descsz + 3) & ~3
    assert api == 24, (path, api)


if __name__ == "__main__":
    for binary in sys.argv[2:]:
        check(sys.argv[1], Path(binary))
