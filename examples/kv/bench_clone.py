"""Measure APFS private file data while the previous KV generation stays open."""
import csv
import ctypes
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from bench_blocks import fixture, measure

if sys.platform != "darwin":
    raise SystemExit("APFS private-size measurement requires macOS")

libc = ctypes.CDLL(None, use_errno=True)
libc.fgetattrlist.argtypes = [ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong]


def private_bytes(stream):
    # sys/attr.h: attrlist with only ATTR_CMNEXT_PRIVATESIZE in forkattr.
    attrs = (ctypes.c_uint32 * 6)(5, 0, 0, 0, 0, 0x8)
    result = ctypes.create_string_buffer(12)
    if libc.fgetattrlist(stream.fileno(), attrs, result, len(result), 0x20):  # FSOPT_ATTR_CMN_EXTENDED
        raise OSError(ctypes.get_errno(), "private allocation unavailable")
    if int.from_bytes(result.raw[:4], sys.byteorder) != len(result):
        raise ValueError("unexpected private allocation response")
    return int.from_bytes(result.raw[4:], sys.byteorder)


def main(before, after):
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["keys", "round", "version", "ms", "logical_bytes", "private_bytes"])
    with tempfile.TemporaryDirectory() as work:
        db = Path(work) / "current"
        for count in (2048, 16384):
            data = fixture(count)
            cases = [("599", before), ("600", after)]
            for turn in range(13):
                for version, app in cases:
                    db.write_bytes(data)
                    db.chmod(0o600)
                    with db.open("rb") as previous:
                        elapsed, _ = measure(app, db)
                        with db.open("rb") as current:
                            private = private_bytes(current)
                            result = current.read()
                        assert previous.read() == data
                    assert result.endswith(b"KVC1-END\n")
                    if turn:
                        out.writerow([count, turn, version, elapsed, len(result), private])
                    else:
                        keys = ["k00000", "k00001", f"k{count-1:05}"]
                        values = subprocess.check_output([app, db, "get-many", *keys])
                        assert json.loads(values) == ["512", "new", "x" * 480]
                        subprocess.run([app, db, "check"], stdout=subprocess.DEVNULL, check=True)
                cases.reverse()


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
