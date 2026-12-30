"""Exercise the actual ELF parser and both independently linked images in QEMU."""
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

src = Path(__file__).resolve().parents[2] / "examples/kernel/riscv64"
sys.path.insert(0, str(src))
import build_elf

missing = [tool for tool in ("llvm-mc", "llvm-nm", "ld.lld", "qemu-system-riscv64")
           if not shutil.which(tool)]
if missing:
    print("Missing tools:", ", ".join(missing))
    sys.exit(77)


def changed(image, offset, value, fmt="Q"):
    modified = bytearray(image)
    struct.pack_into("<" + fmt, modified, offset, value)
    return bytes(modified)


with tempfile.TemporaryDirectory() as work:
    out = Path(work)
    build_elf.build(out, src / "sum.lsyn", src / "squares.lsyn", sys.argv[1])
    first, second, kernel = [out / (name + ".elf") for name in ("first", "second", "kernel")]
    for file in (first, second, kernel):
        assert not subprocess.check_output(["llvm-nm", "-u", file])
    assert b"syntrel_entry_stack_as_program" not in subprocess.check_output(["llvm-nm", kernel])
    one, two = first.read_bytes(), second.read_bytes()
    assert one != two
    assert struct.unpack_from("<Q", one, 24) == struct.unpack_from("<Q", two, 24) == (0x80100000,)
    n, m = 1500000, 2000000
    total = n * (n + 1) // 2
    squares = m * (m + 1) * (2 * m + 1) // 6

    def boot(expected=None, status=0, markers=(b"SQ", b"QS")):
        result = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", "1",
                                 "-icount", "shift=3", "-m", "128M", "-bios", "none", "-display",
                                 "none", "-monitor", "none", "-serial", "stdio", "-nic", "none",
                                 "-kernel", kernel], capture_output=True, timeout=10)
        assert result.returncode == status, result
        if status == 13:
            assert not result.stdout, result
            return
        assert result.stdout[:-68] in markers and result.stdout.endswith(b"\n"), result
        a, b, x, y = [int(value, 16) for value in result.stdout[-68:].split()]
        assert (a, b) == expected, result
        if not status:
            assert min(x, y) >= 2, result

    def replace(a, b):
        first.write_bytes(a)
        second.write_bytes(b)
        build_elf.embed(out)

    boot((total, squares))
    replace(two, one)
    boot((squares, total))
    # Shift the entry by one page and place the compiler's stack metadata
    # on a second read-only page. The old entry would now trap immediately.
    padded = (src / "user.S").read_text().replace("_user:", "    .zero 4096\n_user:")
    padded += '\n.section .rodata,"a"\n.zero 4096\n'
    subprocess.run(["llvm-mc", "-triple=riscv64-unknown-none-elf", "-mattr=+m,+a,+c",
                    "-filetype=obj", "-o", out / "padded.o"], input=padded.encode(), check=True)
    build_elf.link(out, "user.ld", ["padded.o", "first.o"], "padded.elf")
    shifted = (out / "padded.elf").read_bytes()
    assert struct.unpack_from("<Q", shifted, 24) == (0x80101000,)
    assert struct.unpack_from("<Q", shifted, 152)[0] > 4096
    replace(shifted, two)
    boot((total, squares))
    # A user fault in the first program leaves the second running.
    offset = struct.unpack_from("<Q", one, 72)[0]
    replace(changed(one, offset, 0, "I"), two)
    boot((2, squares), 9, (b"Q",))

    # Invalid headers abort before either slot starts. The kernel consumes
    # only the fixed header and program headers, not section metadata.
    invalid = [
        one[:175], one[:8192], changed(one, 0, 0), changed(one, 4, 1, "B"),
        changed(one, 5, 2, "B"), changed(one, 16, 3, "H"), changed(one, 18, 62, "H"),
        changed(one, 24, 0x80110000), changed(one, 24, 0x80100001),
        changed(one, 32, 0xffffffffffffffff), changed(one, 48, 4, "I"),
        changed(one, 54, 48, "H"), changed(one, 56, 3, "H"),
        changed(one, 64, 2, "I"), changed(one, 68, 7, "I"),
        changed(one, 72, 0xfffffffffffff000), changed(one, 80, 0x801e0000),
        changed(one, 88, 0x80000000), changed(one, 96, 0xffffffffffffffff),
        changed(one, 104, 0), changed(one, 112, 1), changed(one, 124, 6, "I"),
        changed(one, 128, offset), changed(one, 128, 4097), changed(one, 136, 0x80100000),
        changed(one, 168, 0),
    ]
    for index, bad in enumerate(invalid):
        if index % 2:
            replace(one, bad)
        else:
            replace(bad, two)
        boot(status=13)
