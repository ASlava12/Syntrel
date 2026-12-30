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

    assert struct.unpack_from("<H", one, 56) == (3,)
    assert struct.unpack_from("<QQ", one, 208) == (8, 16)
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
        changed(one, 54, 48, "H"), changed(one, 56, 4, "H"),
        changed(one, 64, 2, "I"), changed(one, 68, 7, "I"),
        changed(one, 72, 0xfffffffffffff000), changed(one, 80, 0x801e0000),
        changed(one, 88, 0x80000000), changed(one, 96, 0xffffffffffffffff),
        changed(one, 104, 0), changed(one, 112, 1), changed(one, 124, 6, "I"),
        changed(one, 128, offset), changed(one, 128, 4097), changed(one, 136, 0x80100000),
        changed(one, 168, 0), one[:231], one[:12295],
        changed(one, 176, 2, "I"), changed(one, 180, 7, "I"), changed(one, 180, 4, "I"),
        changed(one, 184, 8192), changed(one, 184, 12289), changed(one, 184, 0xfffffffffffff000),
        changed(one, 192, 0x80110000), changed(one, 200, 0x80000000),
        changed(one, 208, 17), changed(one, 216, 0), changed(one, 216, 16385),
        changed(one, 216, 0xffffffffffffffff), changed(one, 224, 1),
    ]
    for index, bad in enumerate(invalid):
        if index % 2:
            replace(one, bad)
        else:
            replace(bad, two)
        boot(status=13)

    # Build small alternate startup stubs around the same Syntrel objects.
    def variant(name, source, obj="first.o"):
        subprocess.run(["llvm-mc", "-triple=riscv64-unknown-none-elf", "-mattr=+m,+a,+c",
                        "-filetype=obj", "-o", out / "variant.o"], input=source.encode(), check=True)
        build_elf.link(out, "user.ld", ["variant.o", obj], name + ".elf")
        return (out / (name + ".elf")).read_bytes()

    start = (src / "user.S").read_text()
    no_data = start.split('.section .data')[0].replace(
        "    la t0, step_budget\n    ld a4, 0(t0)", "    li a4, 80000000")
    legacy = variant("legacy", no_data.replace("la a2, result", "mv a2, sp").replace(
        "    la t0, result\n    ld a1, 0(t0)", "    ld a1, 0(sp)"))
    assert struct.unpack_from("<H", legacy, 56) == (2,)
    replace(legacy, two)
    boot((total, squares))

    # An unmapped page just after RW must fault, as must instruction fetch
    # inside RW. Both leave the other program running.
    for instruction, cause in [("li t0, 0x80121000; sb zero, 0(t0)", 15),
                               ("la t0, result; jr t0", 12)]:
        fault = variant("faulting", start.replace("_user:", "_user:\n    " + instruction))
        replace(fault, two)
        boot((cause, squares), 9, (b"Q",))

    # Dirty all program frames before loading so BSS and page padding cannot
    # accidentally pass simply because QEMU started with empty RAM.
    dirty = (src / "elf.S").read_text().replace("load_programs:", """load_programs:
    la t0, program_pool
    li t1, 98304
    add t1, t1, t0
    li t2, -1
dirty_next:
    sd t2, 0(t0)
    addi t0, t0, 8
    bltu t0, t1, dirty_next""")
    (out / "dirty.S").write_text(dirty)
    probe = """
    la t0, result
    li t1, 0x80123000
check_byte:
    lbu t2, 0(t0)
    bnez t2, invalid
    addi t0, t0, 1
    bltu t0, t1, check_byte
    addi s1, s0, 41
    sb s1, -1(t1)
"""
    check = """
    li t1, 0x80123000
    lbu t2, -1(t1)
    bne s1, t2, invalid
    j done
invalid:
    unimp
done:
"""
    def checked(source):
        return source.replace("    li a7, 65536", probe + "    li a7, 65536").replace(
            "    li a7, 1\n", check + "    li a7, 1\n") + "\n    .zero 8193\n"

    mixed = variant("mixed", checked(start))
    pure = variant("pure", checked(no_data + '\n.section .bss,"aw",@nobits\nresult:\n    .zero 8\n'), "second.o")
    assert struct.unpack_from("<QQ", pure, 208) == (0, 8201)
    assert struct.unpack_from("<QQ", mixed, 208) == (8, 8209)
    first.write_bytes(mixed)
    second.write_bytes(pure)
    subprocess.run(["llvm-mc", "-I", src, "-triple=riscv64-unknown-none-elf",
                    "-mattr=+m,+a,+c,+zicsr,+zifencei", "-filetype=obj",
                    "dirty.S", "-o", "dirty.o"], cwd=out, check=True)
    objects = [fn + ".o" for group in build_elf.KERNEL.values() for fn in group]
    build_elf.link(out, "virt.ld", ["dirty.o", *objects], "kernel.elf")
    boot((total, squares))
