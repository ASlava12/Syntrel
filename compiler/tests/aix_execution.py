"""Run two self-contained AIX .text pairs inside a Linux PPC64 test shell."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from aix_object import inspect_entry


def wrap(tmp, caller, callee, out):
    main, code, calls = inspect_entry(caller, "main")
    entry, body, relocations = inspect_entry(callee, "syntrel_entry")
    # Only direct calls to the pure Syntrel function are supported here.
    # No TOC, dynamic imports, global data or emulated AIX system calls.
    assert calls and not relocations
    image = bytearray(code)
    image.extend(bytes(-len(image) % 32))
    for pos, target, bits, kind in calls:
        assert target == (b".syntrel_entry", 0, 0, 2)
        assert (bits, kind) == (0x99, 0x1a)  # R_RBR
        branch, = struct.unpack_from(">I", code, pos)
        assert branch & 0xfc000003 == 0x48000001
        delta = len(image) + entry - pos
        assert 0 < delta < (1 << 25) and delta % 4 == 0
        struct.pack_into(">I", image, pos, 0x48000001 | delta)
    (tmp / "code.bin").write_bytes(image + body)
    # Reserve the caller linkage area and pass main's status to Linux exit.
    (tmp / "start.s").write_text(f"""
.text
.globl _start
_start:
    stdu 1,-128(1)
    bl driver+{main}
    li 0,1
    sc
.balign 32
driver:
    .incbin "code.bin"
""")
    subprocess.run(["clang", "--target=powerpc64-unknown-linux-musl", "-c", "start.s",
                    "-o", "start.o"], cwd=tmp, check=True)
    subprocess.run(["ld.lld", "-static", "-e", "_start", "start.o", "-o", out],
                   cwd=tmp, check=True)


def build(cli, directory):
    root = Path(__file__).resolve().parents[2]
    targets = subprocess.check_output([cli, "targets"], text=True).splitlines()
    triple = dict(row.split("\t") for row in targets)["aix-ppc64"]
    out = Path(directory).resolve()
    out.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory() as work:
        tmp = Path(work)
        for name, source, driver in [
            ("add", "working/fixed_add.lsyn", "examples/portable/driver.c"),
            ("overhead", "edge/http/http2/fragments.lsyn", "compiler/portable/check_http2.c"),
        ]:
            subprocess.run([cli, "emit-object", root / "examples" / source, name,
                            tmp / "entry.o", "aix-ppc64"], check=True)
            subprocess.run(["clang", "--target=" + triple, "-ffreestanding", "-Os",
                            "-I", root / "compiler/include", "-c", root / driver,
                            "-o", tmp / "main.o"], check=True)
            wrap(tmp, (tmp / "main.o").read_bytes(), (tmp / "entry.o").read_bytes(), out / name)


if __name__ == "__main__":
    if not __debug__ or len(sys.argv) != 3:
        sys.exit("usage: python3 -B aix_execution.py SYNTREL OUTPUT_DIRECTORY (assertions required)")
    build(*sys.argv[1:])
