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


# The harness checks every output byte, including fragmented placement
# and temporary exhaustion, starting at the actual kernel step limit.
measurements = subprocess.check_output(
    [sys.executable, src / "bench_sv39.py", sys.argv[1], "--loader", "--steps"],
    text=True, timeout=30)
if sys.version_info >= (3, 9):
    from loader_bound import check
    bound = check(sys.argv[1])
    for row in measurements.splitlines():
        case, steps = row.split("\t")
        assert 0 < int(steps) <= bound, (case, steps, bound)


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

    def boot(expected=None, status=0, markers=(b"SQ", b"QS"), records=(), solo=(), slots=2, harts=1):
        result = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", str(harts),
                                 "-icount", "shift=3", "-m", "128M", "-bios", "none", "-display",
                                 "none", "-monitor", "none", "-serial", "stdio", "-nic", "none",
                                 "-kernel", kernel], capture_output=True, timeout=10)
        assert result.returncode == status, result
        if status in (8, 13, 14):
            assert not result.stdout, result
            return
        summary, *rows = result.stdout.splitlines(keepends=True)
        width = 34 * slots
        assert summary[:-width] in markers and summary.endswith(b"\n"), result
        words = [int(value, 16) for value in summary[-width:].split()]
        assert len(words) == 2 * slots and len(rows) == len(records), result
        counts = [0] * slots
        for pid, (row, record) in enumerate(zip(rows, records), 1):
            tag, ident, slot, kind, value, switches = row.split()
            assert tag == b"P" and int(ident, 16) == pid, row
            slot, switches = int(slot, 16), int(switches, 16)
            assert (slot, kind, int(value, 16)) == record, row
            if kind == b"R" or pid in solo:
                assert switches == 0, row
            elif kind == b"E":
                assert switches >= 2, row
            counts[slot] += switches
        if records:
            assert counts == words[slots:], result
        assert tuple(words[:slots]) == expected, result
        if not status and not solo:
            active = {r[0] for r in records} if records else range(slots)
            assert all(words[slots + i] >= 2 for i in active), result

    def replace(a, b):
        first.write_bytes(a)
        second.write_bytes(b)
        build_elf.embed(out)

    assert struct.unpack_from("<H", one, 56) == (3,)
    assert struct.unpack_from("<QQ", one, 208) == (8, 16)
    boot((total, squares))
    boot((total, squares), harts=4)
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
        changed(one, 208, 17), changed(one, 216, 0), changed(one, 216, 65537),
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
    la t1, program_limit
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

    # Check memory and CPU permissions at the handoff itself, including
    # the complete released extent, before a new image can overwrite it.
    audit = (src / "elf.S").read_text().replace("slot_free:", """slot_free:
    csrr t0, satp
    csrr t1, pmpcfg0
    or t0, t0, t1
    csrr t1, pmpcfg2
    or t0, t0, t1
    csrr t1, mscratch
    or t0, t0, t1
    bnez t0, fail
    la t0, state
    ld t1, 8(t0)
    srl t1, t1, s0
    andi t1, t1, 1
    bnez t1, fail
    la t0, roots
    slli t1, s0, 3
    add t0, t0, t1
    ld t0, 0(t0)
    bnez t0, fail
    mv a0, s2
    li a1, 64
    call check_clean
    mv a0, s1
    li a1, EXTENT_BYTES
    call check_clean
    la t0, state
    ld t0, 8(t0)
    bnez t0, peer_live
    la a0, extents
    li a1, 640
    call check_clean
peer_live:
    la a0, task_bounds
    slli t1, s0, 4
    add a0, a0, t1
    li a1, 16
    call check_clean
    la a0, contexts
    li a1, 272
    mul t0, s0, a1
    add a0, a0, t0
    call check_clean
    la a0, trap_stack_top
    addi a0, a0, -272
    li a1, 272
    call check_clean""")
    audit = audit.replace("released_range:", """released_range:
    ld a0, 0(s3)
    ld a1, 8(s3)
    beqz a1, empty_record
    sub a1, a1, a0
    call check_clean
empty_record:""")
    audit += """
check_clean:
    add a1, a0, a1
read_word:
    ld t0, 0(a0)
    bnez t0, fail
    addi a0, a0, 8
    bltu a0, a1, read_word
    ret
"""

    def queued(a, b, *images):
        first.write_bytes(a)
        second.write_bytes(b)
        for i, image in enumerate(images):
            (out / f"queued_{i}.elf").write_bytes(image)
        build_elf.queue_images(out, len(images))
        subprocess.run(["llvm-mc", "-I", src, "-triple=riscv64-unknown-none-elf",
                        "-mattr=+m,+a,+c,+zicsr,+zifencei", "-filetype=obj",
                        "-o", "audit.o"], cwd=out, input=audit.encode(), check=True)
        build_elf.link(out, "virt.ld", ["audit.o", *objects], "kernel.elf")

    # This first program fills its stack, then terminates without using
    # the Syntrel wrapper. The peer must stay runnable across the replacement.
    fill = """
    li t0, 65536
    sub t0, sp, t0
    li t1, -1
fill_stack:
    sd t1, 0(t0)
    addi t0, t0, 8
    bltu t0, sp, fill_stack
    la t0, step_budget
    sd t1, 0(t0)
    la t0, result
    sd t1, 0(t0)
    li a0, 0
    li a1, 99
    li a7, 1
    ecall
"""
    fresh = "\n" + "".join(f"    bnez x{i}, stale\n" for i in range(1, 32) if i not in (2, 8))
    fresh += """
    li t0, 65536
    sub t0, sp, t0
read_stack:
    ld t1, 0(t0)
    bnez t1, stale
    addi t0, t0, 8
    bltu t0, sp, read_stack
    la t0, result
    ld t1, 0(t0)
    bnez t1, stale
    la t0, step_budget
    ld t1, 0(t0)
    li t0, 80000000
    beq t1, t0, clean
stale:
    unimp
clean:
"""
    old = variant("old", start.replace("_user:", "_user:" + fill))
    new = variant("new", start.replace("_user:", "_user:" + fresh))
    queued(old, two, new)
    boot((total, squares))
    queued(two, old, new)
    boot((squares, total))
    # A fault or a rejected pending file remains visible in the exit mask.
    crashed = variant("crashed", start.replace("_user:", "_user:" + fill.replace("ecall", "unimp")))
    queued(crashed, two, new)
    boot((total, squares), 9)
    queued(old, two, one[:32], changed(one, 0, 0), new)
    boot((total, squares), 9)
    queued(old, two, one[:32])
    boot((99, squares), 9, (b"Q",))
    # More than one reuse of the same slot. A legacy image has no RW mapping.
    queued(old, two, old, old, legacy)
    boot((total, squares))

    # Exercise the documented build switch and the uninstrumented kernel.
    subprocess.run([sys.executable, "-B", src / "build_elf.py", out, "--cli", sys.argv[1],
                    "--next", src / "squares.lsyn", "--next", src / "sum.lsyn"], check=True)
    boot((squares, total), markers=(b"SQSQ", b"SQQS"))

    # The same binary must see a distinct stable ID for every launch, even
    # when three consecutive programs run on the same physical pages.
    subprocess.run([sys.executable, "-B", src / "build_elf.py", out, "--cli", sys.argv[1],
                    "--results", "--first", src / "identity.lsyn",
                    "--next", src / "identity.lsyn", "--next", src / "identity.lsyn"], check=True)
    identity = first.read_bytes()
    boot((4, squares), markers=(b"Q",), records=[
        (0, b"E", 1), (1, b"E", squares), (0, b"E", 3), (0, b"E", 4)])
    first.write_bytes(one)
    second.write_bytes(identity)
    build_elf.embed(out, results=True)
    boot((total, 4), markers=(b"S",), records=[
        (0, b"E", total), (1, b"E", 2), (1, b"E", 3), (1, b"E", 4)])

    # A rejected image reserves its sequence number but never runs.
    # A successful successor cannot erase either that error or the user fault.
    first.write_bytes(crashed)
    second.write_bytes(two)
    (out / "queued_0.elf").write_bytes(one[:32])
    build_elf.embed(out, results=True)
    boot((4, squares), 9, (b"Q",), records=[
        (0, b"F", 2), (1, b"E", squares), (0, b"R", 13), (0, b"E", 4)])

    # Full-sized BSS plus text and constants. Verify the last writable byte
    # really belongs to this task even as the peer uses the adjacent pages.
    build_elf.build(out, src / "sum.lsyn", src / "squares.lsyn", sys.argv[1], results=True)
    def large_image(pages, probe=""):
        text_extra = min(15, pages - 18)
        data_extra = pages - 18 - text_extra
        source = start.replace("_user:", f"""    .zero {text_extra * 4096}
_user:
    {probe}
    li s1, 0x8012ffff
    lbu t0, 0(s1)
    bnez t0, invalid_tail
    li t0, 77
    sb t0, 0(s1)""").replace("    li a7, 1\n", """    lbu t0, 0(s1)
    li t1, 77
    bne t0, t1, invalid_tail
    li a7, 1
""").replace("    unimp", "invalid_tail:\n    unimp")
        source += f'\n.section .rodata,"a"\n.zero {data_extra * 4096}\n.section .bss,"aw",@nobits\n'
        image = variant("large", source + "\n    .zero 65520\n")
        lengths = [struct.unpack_from("<Q", image, pos)[0] for pos in (104, 160, 216)]
        assert sum((size + 4095) // 4096 for size in lengths) == pages, lengths
        return image

    large, full, oversize = [large_image(n) for n in (21, 43, 44)]
    # Exactly 21 + 3 pages, in either direction, with real timer switches.
    queued(large, two)
    boot((total, squares))
    queued(two, large)
    boot((squares, total))
    # Even a faulting large owner returns all 21 pages to its successor.
    code_offset = struct.unpack_from("<Q", large, 72)[0]
    entry_offset = struct.unpack_from("<Q", large, 24)[0] - 0x80100000
    queued(changed(large, code_offset + entry_offset, 0, "I"), two, large)
    boot((total, squares), 9)
    replace(oversize, two)
    boot(status=14)

    # Verify an interior physical allocation is actually reused with both
    # neighbours still running. Also run the scrub audit on every exit.
    interior = audit.replace("publish_image:", """publish_image:
    li t0, 4
    bne s6, t0, publish_checked
    la t0, state
    ld t0, 8(t0)
    li t1, 5
    bne t0, t1, fail
    la t0, extents
    ld t1, 72(t0)
    ld t2, 0(s1)
    bne t1, t2, fail
    ld t1, 160(t0)
    bgtu s8, t1, fail
publish_checked:""")

    def report_images(a, b, *images, slots=2, instrument=None):
        first.write_bytes(a)
        second.write_bytes(b)
        for i, image in enumerate(images):
            (out / f"queued_{i}.elf").write_bytes(image)
        build_elf.queue_images(out, len(images), results=True, slots=slots)
        if instrument is not None:
            subprocess.run(["llvm-mc", "-I", src, "-triple=riscv64-unknown-none-elf",
                            "-mattr=+m,+a,+c,+zicsr,+zifencei", "-filetype=obj",
                            "-o", "interior.o"], cwd=out, input=instrument.encode(), check=True)
            build_elf.link(out, "virt.ld", ["interior.o", *objects, "process_row.o"], "kernel.elf")
        else:
            build_elf.embed(out, results=True)

    # A full-pool image serializes the starting pair but preserves both IDs.
    report_images(full, two)
    boot((squares, 0), markers=(b"SQ",), records=[
        (0, b"E", total), (0, b"E", squares)], solo=(1, 2))
    report_images(two, full)
    boot((total, 0), markers=(b"QS",), records=[
        (0, b"E", squares), (0, b"E", total)], solo=(1, 2))
    # Temporary pressure must not consume the queue entry. The 43-page
    # successor runs once after the peer exits, then returns all pages.
    report_images(one, two, full, identity)
    boot((total, 4), markers=(b"SQS",), records=[
        (0, b"E", total), (1, b"E", squares), (1, b"E", total), (1, b"E", 4)],
        solo=(3, 4))
    # Refill the suspended context as well as the live trap frame.
    report_images(full, two, identity)
    boot((squares, 3), markers=(b"SQ",), records=[
        (0, b"E", total), (0, b"E", squares), (1, b"E", 3)], solo=(1,))
    report_images(one, two, full, identity, one)
    boot((total, 4), markers=(b"SQSS",), records=[
        (0, b"E", total), (1, b"E", squares), (1, b"E", total),
        (1, b"E", 4), (0, b"E", total)], solo=(3,))
    report_images(full, two, full, identity, one)
    boot((4, total), markers=(b"SQSS",), records=[
        (0, b"E", total), (0, b"E", squares), (0, b"E", total),
        (0, b"E", 4), (1, b"E", total)], solo=(1, 2, 3))
    report_images(full, two, one[:32], identity)
    boot((squares, 4), 10, (b"SQ",), records=[
        (0, b"E", total), (0, b"E", squares), (1, b"R", 13), (1, b"E", 4)], solo=(1,))
    # Permanent exhaustion is reported separately from malformed ELF.
    report_images(one, two, oversize, identity)
    boot((4, squares), 9, records=[
        (0, b"E", total), (1, b"E", squares), (0, b"R", 14), (0, b"E", 4)])

    # Skip two permanent failures, wait on PID 5, then refill both slots.
    report_images(one, two, one[:32], oversize, full, identity, one)
    boot((total, 6), 9, (b"SQSS",), records=[
        (0, b"E", total), (1, b"E", squares), (0, b"R", 13), (0, b"R", 14),
        (1, b"E", total), (1, b"E", 6), (0, b"E", total)], solo=(5,))

    # The middle process finishes first. Its replacement runs between two
    # surviving owners, retaining its PID and an independent timer count.
    report_images(one, identity, two, identity, slots=3, instrument=interior)
    boot((total, 4, squares), slots=3, records=[
        (0, b"E", total), (1, b"E", 2), (2, b"E", squares), (1, b"E", 4)])
    report_images(one, crashed, two, identity, slots=3, instrument=interior)
    boot((total, 4, squares), 16, slots=3, records=[
        (0, b"E", total), (1, b"F", 2), (2, b"E", squares), (1, b"E", 4)])
    # A full 62-page owner leaves room for two more 22-page processes
    # in the four-slot pool. PID 4 waits for the short third image to exit.
    report_images(full, two, identity, identity, slots=4)
    boot((total, squares, 4, 0), slots=4, records=[
        (0, b"E", total), (1, b"E", squares), (2, b"E", 3), (2, b"E", 4)])
    for slots in range(5, 9):
        report_images(*([identity] * slots), slots=slots)
        boot(tuple(range(1, slots + 1)), markers=(b"",), slots=slots,
             records=[(i, b"E", i + 1) for i in range(slots)])

    # Inject bad placement results at the ABI boundary. The machine-side
    # check must reject overlaps with the same ELF or either live range.
    for bad_start in ("ld s11, 0(s1)", "la t0, extents; ld s11, 0(t0)",
                      "la t0, extents; ld s11, 48(t0)", "ld t0, 0(s1); sd t0, 16(s1)",
                      "ld t0, 16(s1); sd t0, 32(s1)"):
        invalid = audit.replace("    ld s11, 1000(sp)", f"""
    ld s11, 1000(sp)
    beqz s0, good_first
    {bad_start}
good_first:""")
        assert invalid != audit
        report_images(one, two, instrument=invalid)
        boot(status=8)

    # Slot 0 releases 22 pages. Another 18 lie between live slots 1 and 2.
    # Neither fits 37 pages. Verify the stack is below the live middle
    # owner and the ELF fills the upper hole before either neighbour exits.
    split = audit.replace("publish_image:", """publish_image:
    li t0, 4
    bltu s6, t0, split_checked
    la t0, state
    ld t0, 8(t0)
    li t1, 6
    bne t0, t1, fail
    la t0, extents
    ld t1, 80(t0)
    bgtu s8, t1, fail
    ld t1, 152(t0)
    ld t2, 0(s1)
    bne t2, t1, fail
    ld t1, 160(t0)
    ld t2, 40(s1)
    bne t2, t1, fail
split_checked:""")
    fit = large_image(18)
    report_images(identity, two, two, fit, slots=3, instrument=split)
    boot((total, squares, squares), markers=(b"SQQ", b"QSQ", b"QQS"), slots=3, records=[
        (0, b"E", 1), (1, b"E", squares), (2, b"E", squares), (0, b"E", total)])
    offset = struct.unpack_from("<Q", fit, 72)[0] + struct.unpack_from("<Q", fit, 24)[0] - 0x80100000
    report_images(identity, two, two, changed(fit, offset, 0, "I"), fit, slots=3, instrument=split)
    boot((total, squares, squares), 16, (b"SQQ", b"QSQ", b"QQS"), slots=3, records=[
        (0, b"E", 1), (1, b"E", squares), (2, b"E", squares),
        (0, b"F", 2), (0, b"E", total)])

    # A 23-page ELF cannot use 22 + 18. Once slot 2 releases another
    # 22 pages the upper hole grows to 40. The 42-page process can start.
    retry = audit.replace("publish_image:", """publish_image:
    li t0, 5
    bne s6, t0, retry_checked
    la t0, state
    ld t0, 8(t0)
    li t1, 10
    bne t0, t1, fail
    ld t1, 0(s1)
    bgeu s8, t1, fail
retry_checked:""")
    report_images(identity, two, one, two, large_image(23), slots=4, instrument=retry)
    boot((1, squares, total, squares), markers=(b"SQQS", b"SQSQ", b"SSQQ"), slots=4, records=[
        (0, b"E", 1), (1, b"E", squares), (2, b"E", total),
        (3, b"E", squares), (2, b"E", total)])

    # RX needs 3 pages, R needs 1 and RW needs 16. The 22-page hole must
    # hold RX + stack, with the other segments in the separate 18-page hole.
    scattered = audit.replace("publish_image:", """publish_image:
    li t0, 4
    bltu s6, t0, scatter_checked
    la t0, state
    ld t0, 8(t0)
    li t1, 6
    bne t0, t1, fail
    la t0, extents
    ld t1, 80(t0)
    ld t2, 8(s1)
    bgtu t2, t1, fail
    bgtu s8, t1, fail
    ld t1, 152(t0)
    ld t2, 16(s1)
    bltu t2, t1, fail
    ld t2, 32(s1)
    bltu t2, t1, fail
scatter_checked:""")
    image20 = large_image(20)
    report_images(identity, two, two, image20, slots=3, instrument=scattered)
    boot((total, squares, squares), markers=(b"SQQ", b"QSQ", b"QQS"), slots=3, records=[
        (0, b"E", 1), (1, b"E", squares), (2, b"E", squares), (0, b"E", total)])
    for instruction, cause in [("li t0, 0x80100000; sb zero, 0(t0)", 15),
                               ("li t0, 0x80110000; sb zero, 0(t0)", 15),
                               ("li t0, 0x80110000; jr t0", 12),
                               ("la t0, result; jr t0", 12)]:
        faulty = large_image(20, instruction)
        report_images(identity, two, two, faulty, image20, slots=3, instrument=scattered)
        boot((total, squares, squares), 16, (b"SQQ", b"QSQ", b"QQS"), slots=3, records=[
            (0, b"E", 1), (1, b"E", squares), (2, b"E", squares),
            (0, b"F", cause), (0, b"E", total)])

    # With one fewer RX page, RX and R fit next to the stack. RW still
    # needs a different range and must use its own physical PTE base.
    separate_rw = scattered.replace("    bltu t2, t1, fail\n    ld t2, 32(s1)",
                                    "    bgeu t2, t1, fail\n    ld t2, 32(s1)")
    assert separate_rw != scattered
    report_images(identity, two, two, large_image(19), slots=3, instrument=separate_rw)
    boot((total, squares, squares), markers=(b"SQQ", b"QSQ", b"QQS"), slots=3, records=[
        (0, b"E", 1), (1, b"E", squares), (2, b"E", squares), (0, b"E", total)])

    # Reserve three pages in unused extent records to create holes of 16,
    # 16, 16 and 11 pages. Both slots must run with detached tables.
    reserved = []
    verify = []
    for page, offset in [(16, 592), (33, 608), (50, 624)]:
        reserved.append(f"""
    la t0, program_pool
    li t1, {page} * 4096
    add t0, t0, t1
    li t1, 4096
    add t1, t1, t0
    la t2, extents
    sd t0, {offset}(t2)
    sd t1, {offset + 8}(t2)
    li t2, 0x1234
    sd t2, 0(t0)
    sd t2, -8(t1)""")
        verify.append(f"""
    la t0, program_pool
    li t1, {page} * 4096
    add t0, t0, t1
    li t1, 4096
    add t1, t1, t0
    li t2, 0x1234
    ld t3, 0(t0)
    bne t2, t3, fail
    ld t3, -8(t1)
    bne t2, t3, fail""")
    detached = audit.replace("load_programs:", "load_programs:" + "".join(reserved))
    detached = detached.replace("    li a1, 640\n    call check_clean",
                                "    li a1, 592\n    call check_clean" + "".join(verify))
    detached = detached.replace("publish_image:", """publish_image:
    ld t0, 56(s1)
    ld t1, 64(s1)
    beq t0, t1, fail
    ld t0, 48(s1)
    ld t1, 72(s1)
    beq t0, t1, fail""")
    report_images(one, two, identity, instrument=detached)
    boot((3, squares), records=[
        (0, b"E", total), (1, b"E", squares), (0, b"E", 3)])
    report_images(crashed, two, one, instrument=detached)
    boot((total, squares), 9, records=[
        (0, b"F", 2), (1, b"E", squares), (0, b"E", total)])

    # A proposed table run cannot overlap either stack or a live root.
    for source in ("mv t0, s11", "la t0, extents; ld t0, 48(t0)",
                   "la t0, extents; ld t0, 64(t0)"):
        invalid = audit.replace("    ld t0, 1008(sp)", f"""
    ld t0, 1008(sp)
    beqz s0, first_root
    {source}
first_root:""")
        assert invalid != audit
        report_images(one, two, instrument=invalid)
        boot(status=8)

    # Use the same binaries and FIFO in the parallel loader. Records are
    # ordered by PID even when console bytes arrive in a different order.
    def smp_boot(harts, records, markers=b"", status=0, serial=None):
        result = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", str(harts),
                                 "-m", "128M", "-bios", "none", "-display", "none",
                                 "-monitor", "none", "-serial", "stdio", "-nic", "none",
                                 "-kernel", kernel], input=serial, capture_output=True, timeout=12)
        assert result.returncode == status, result
        console, *rows = result.stdout.splitlines()
        assert sorted(console) == sorted(markers) and len(rows) == len(records), result
        for pid, (row, record) in enumerate(zip(rows, records), 1):
            tag, ident, slot, kind, value, switches = row.split()
            assert tag == b"P" and int(ident, 16) == pid and int(switches, 16) == 0, row
            expected_slot, expected_kind, expected_value = record
            assert 0 <= int(slot, 16) < harts, row
            if expected_slot is not None:
                assert int(slot, 16) == expected_slot, row
            assert (kind, int(value, 16)) == (expected_kind, expected_value), row
        return console

    subprocess.run([sys.executable, "-B", src / "build_elf.py", out, "--cli", sys.argv[1],
                    "--smp", "--next", src / "squares.lsyn", "--next", src / "sum.lsyn",
                    "--next", src / "identity.lsyn"], check=True)
    smp_boot(2, [(0, b"E", total), (1, b"E", squares), (None, b"E", squares),
                 (None, b"E", total), (None, b"E", 5)], b"SSQQ")

    def smp_images(slots, *images, reader=1):
        first.write_bytes(images[0])
        second.write_bytes(images[1])
        for i, image in enumerate(images[2:]):
            (out / f"queued_{i}.elf").write_bytes(image)
        build_elf.queue_images(out, len(images) - 2, True, slots, reader=reader)
        build_elf.embed(out, smp=True)

    # Eight distinct 64-byte writes, twice per PID. A byte histogram alone
    # cannot distinguish serialized writes from interleaved output.
    client = out / "writer.lsyn"
    client.write_text("""from std import riscv_virt

function program() -> UInt[64]:
    effects [io]
    val pid = riscv_virt.process_id()
    match (64 + pid).try_as::[UInt[8]]():
        case Ok(marker):
            val data = array.fill(marker, 64)
            if riscv_virt.user_write_retry(data, 64, 4) != 64:
                return 0
            if riscv_virt.user_write_retry(data, 64, 4) != 64:
                return 0
            return pid
        case Err(_):
            return 0
""")
    subprocess.run([sys.argv[1], "emit-object", client, "program", out / "writer.o",
                    "riscv64-virt", "--stack-guard", "--export", "program"], check=True)
    writer = variant("writer", start, "writer.o")
    blocks = [bytes([65 + i]) * 64 for i in range(8)] * 2
    writers = [(i, b"E", i + 1) for i in range(8)]
    smp_images(8, *([writer] * 8))
    output = smp_boot(8, writers, b"".join(blocks))
    assert sorted(output[i:i+64] for i in range(0, len(output), 64)) == sorted(blocks), output

    # Zeroing slot 0 of a same-tag bank cannot release a live guard.
    # The inner attempt must return busy, even with a full-width bank.
    locked = out / "locked.lsyn"
    source = (src / "tasks.lsyn").read_text()
    body = "                return console(data, count)"
    assert source.count(body) == 1
    locked.write_text(source.replace(body, """                val bank = atomic.named::[Uart]()
                if bank.exchange(0) != 0:
                    return 0
                atomic.named::[Uart](63).store(1)
                match atomic.try_lock::[Uart]():
                    case Some(unexpected):
                        with take unexpected:
                            return 0
                    case None:
                        return console(data, count)"""))
    obj = out / "parallel_console.o"
    original = obj.read_bytes()
    subprocess.run([sys.argv[1], "emit-object", locked, "parallel_console", obj,
                    "riscv64-virt", "--stack-guard", "--export", "parallel_console"], check=True)
    smp_images(8, *([writer] * 8))
    smp_boot(8, writers, b"".join(blocks))

    def atomic_symbols(path, prefix):
        rows = subprocess.check_output(["llvm-nm", "-S", path]).splitlines()
        return {bytes.fromhex(row[-1][len(prefix):].decode()).decode(): int(row[1], 16)
                for row in map(bytes.split, rows) if row and row[-1].startswith(prefix)}

    lock_prefix = b"__syntrel_atomic_lock_v1_"
    word_prefix = b"__syntrel_atomic_words_v1_"
    assert atomic_symbols(kernel, lock_prefix) == {"kernel::tasks::Uart": 8}
    assert atomic_symbols(kernel, word_prefix)["kernel::tasks::Uart"] == 512
    # Drive each caller through the same deterministic syscall results.
    # The first call gets no retries. The next two must stop at the first
    # positive count, including a short write, without replaying its prefix.
    probe = out / "retry.lsyn"
    probe.write_text("""from std import riscv_virt

function program() -> UInt[64]:
    effects [io]
    val pid = riscv_virt.process_id()
    val data = array.fill((pid & 63) as UInt[8], 64)
    if riscv_virt.user_write_retry(data, 64, 0) != 0:
        return 0
    if riscv_virt.user_write_retry(data, 64, 3) != 17:
        return 0
    if riscv_virt.user_write_retry(data, 64, 1) != 64:
        return 0
    if riscv_virt.user_write_retry(data, 64, 1) != 0:
        return 0
    if riscv_virt.user_write_retry(data, 64, 0) != 64:
        return 0
    return pid
""")
    locked.write_text(source.split("    match atomic.try_lock::[Uart](")[0] + """    val slot = (data[0] & 63) as UInt[6]
    val attempt = atomic.named::[Uart](slot).fetch_add(1)
    if attempt == 2:
        return 17
    if attempt == 4 or attempt >= 7:
        return count
    return 0
""")
    for path, entry, target in [(probe, "program", out / "retry.o"), (locked, "parallel_console", obj)]:
        subprocess.run([sys.argv[1], "emit-object", path, entry, target,
                        "riscv64-virt", "--stack-guard", "--export", entry], check=True)
    retry = variant("retry", start, "retry.o")
    smp_images(2, retry, retry)
    smp_boot(2, writers[:2])
    obj.write_bytes(original)

    for misuse, diagnostic in [
        ("ignore atomic.try_lock::[Uart]()\n    return 0", b"E_RESOURCE"),
        ("with atomic.Guard::[Uart](()):\n        return 0", b"E_VISIBILITY"),
        ("val cell = atomic.LockCell::[Uart](())\n    return 0", b"E_VISIBILITY"),
    ]:
        locked.write_text(source.split("    match atomic.try_lock::[Uart](")[0] +
                          "    " + misuse + "\n")
        invalid_guard = subprocess.run([sys.argv[1], "check", locked], capture_output=True)
        assert invalid_guard.returncode and diagnostic in invalid_guard.stderr, invalid_guard

    hung = variant("hung", start.replace("_user:", "_user: j ."))
    guard = variant("guard", start.replace("_user:", "_user: sd zero, 0(sp)"))
    smp_images(2, crashed, two, new, guard, one[:32], identity, hung, legacy)
    smp_boot(2, [(0, b"F", 2), (1, b"E", squares), (None, b"E", total), (None, b"F", 15),
                 (None, b"R", 13), (None, b"E", 6), (None, b"F", 258), (None, b"E", total)], b"QSS", 16)

    # A full-pool ELF forces the next PID to wait, then a different hart
    # must wake up after the pages return. No PID may be consumed on retry.
    smp_images(2, full, two, identity)
    smp_boot(2, [(0, b"E", total), (0, b"E", squares), (1, b"E", 3)], b"SQ")

    for width in range(2, 9):
        count = width * 3 + 1
        smp_images(width, *([identity] * count))
        smp_boot(width, [(i if i < width else None, b"E", i + 1) for i in range(count)])

    # Every hart must reach its second getpid with a private marker at
    # identical RW and stack addresses, before any of them may return.
    tagged = variant("tagged", start.replace("_user:", """_user:
    li a7, 3
    ecall
    la s1, result
    sd a0, 0(s1)
    sd a0, -8(sp)
    li a7, 3
    ecall
    ld t0, 0(s1)
    bne t0, a0, bad_tag
    ld t0, -8(sp)
    bne t0, a0, bad_tag
    mv a1, a0
    li a0, 0
    li a7, 1
    ecall
bad_tag:
    unimp"""))
    smp_images(8, *([tagged] * 8))
    instrument = (src / "smp.S").read_text().replace("    call syscall_return", """
    ld t1, 72(sp)
    beqz t1, first_pid
    csrr t1, mhartid
    addi t2, t1, 1
    bne t0, t2, corrupt
    li t2, 1
    sll t2, t2, t1
    la t1, concurrent
    amoor.d.aqrl zero, t2, (t1)
    li t2, 255
wait_peers:
    ld t3, 0(t1)
    bne t3, t2, wait_peers
    fence r, rw
first_pid:
    call syscall_return""")
    instrument += '\n.section .bss\n.balign 8\nconcurrent: .zero 8\n'
    def link_probe(instrument):
        subprocess.run(["llvm-mc", "-I", src, "-triple=riscv64-unknown-none-elf",
                        "-mattr=+m,+a,+c,+zicsr,+zifencei", "-filetype=obj", "-o", "probe.o"],
                       input=instrument.encode(), cwd=out, check=True)
        objects = [fn + ".o" for group in build_elf.SMP_KERNEL.values() for fn in group]
        build_elf.link(out, "virt.ld", ["probe.o", *objects, "tick.o", "process_row.o"], "kernel.elf")

    link_probe(instrument)
    smp_boot(8, [(i, b"E", i + 1) for i in range(8)])

    # Simulate an abandoned lock before the first dispatch. All writers
    # must return to U-mode twice, then complete a different syscall. Even
    # queued PIDs must run, without stealing the lock or emitting a byte.
    busy = out / "busy.lsyn"
    # Keep the abandoned-lock probe on two single, bounded syscalls.
    single = client.read_text().replace("user_write_retry(data, 64, 4)", "user_write(data, 64)")
    assert single.count("user_write(data, 64)") == 2
    busy.write_text(single.replace("!= 64:", "!= 0:").replace(
        "            return pid", "            return riscv_virt.process_id()"))
    subprocess.run([sys.argv[1], "emit-object", busy, "program", out / "busy.o",
                    "riscv64-virt", "--stack-guard", "--export", "program"], check=True)
    blocked = variant("blocked", start, "busy.o")
    smp_images(8, *([blocked] * 9))
    uart = lock_prefix.decode() + b"kernel::tasks::Uart".hex()
    held = (src / "smp.S").read_text().replace("    li s6, 1", f"""    la t0, {uart}
    li t1, 1
    amoswap.d.rl zero, t1, (t0)
    li s6, 1""", 1).replace("drained:", f"""drained:
    la t0, {uart}
    ld t0, 0(t0)
    li t1, 1
    bne t0, t1, corrupt""")
    link_probe(held)
    smp_boot(8, writers + [(None, b"E", 9)])

    # Keep one process alive with its stack and RW tags until PID 5 has
    # run on the other hart. A batch barrier would deadlock this test.
    # Require progress in both directions, including while hart zero waits.
    for slow in (0, 1):
        fast = 1 - slow
        smp_images(2, tagged, tagged, crashed, one[:32], tagged)
        instrument = (src / "smp.S").read_text().replace("    call syscall_return", f"""
    ld t1, 72(sp)
    beqz t1, first_pid
    la t1, phase
    li t2, {slow + 1}
    beq t0, t2, hold_peer
    li t2, 5
    beq t0, t2, replacement
wait_hold:
    ld t3, 0(t1)
    beqz t3, wait_hold
    j first_pid
hold_peer:
    li t2, 1
    fence rw, w
    sd t2, 0(t1)
    li t2, 2
wait_replacement:
    ld t3, 0(t1)
    bne t3, t2, wait_replacement
    fence r, rw
    j first_pid
replacement:
    li t2, 2
    fence rw, w
    sd t2, 0(t1)
first_pid:
    call syscall_return""")
        instrument += '\n.section .bss\n.balign 8\nphase: .zero 8\n'
        link_probe(instrument)
        smp_boot(2, [(0, b"E", 1), (1, b"E", 2), (fast, b"F", 2),
                     (fast, b"R", 13), (fast, b"E", 5)], status=16)

    # Force hart 1 through a stale local MSIP with no PID. Then hold hart
    # zero until the peer has cleared it and checked the mailbox again.
    # Publish either before WFI (pending level) or while the hart idles.
    smp_images(2, identity, identity)
    base = (src / "smp.S").read_text()
    assert base.count("idle_wait:\n    wfi") == 1
    for pending in (False, True):
        instrument = base.replace("schedule_elf:", """schedule_elf:
    bnez s0, wait_pid
    la t0, receiver_ready
1:  ld t1, 0(t0)
    beqz t1, 1b
    fence r, rw
""").replace("idle_wait:", """idle_wait:
    beqz s0, do_wait
    bnez s4, do_wait
    li t0, 0x02000004
    lw t1, 0(t0)
    bnez t1, corrupt
    csrr t1, mie
    li t2, 8
    bne t1, t2, corrupt
    csrr t1, mstatus
    andi t1, t1, 8
    bnez t1, corrupt
    la t1, stale_sent
    ld t2, 0(t1)
    bnez t2, ready_now
    li t2, 1
    sd t2, 0(t1)
    fence iorw, iorw
    sw t2, 0(t0)
    fence iorw, iorw
    j do_wait
ready_now:
    la t1, receiver_ready
    fence rw, w
    sd t2, 0(t1)
""" + ("""1:  csrr t1, mip
    andi t1, t1, 8
    beqz t1, 1b
""" if pending else "") + "do_wait:")
        instrument += '\n.section .bss\n.balign 8\nstale_sent: .zero 8\nreceiver_ready: .zero 8\n'
        link_probe(instrument)
        smp_boot(2, [(0, b"E", 1), (1, b"E", 2)])

    # Direct calls, control-flow joins and caller-supplied indices.
    def word_bytes(image):
        names = subprocess.check_output(["llvm-nm", "-S", image]).splitlines()
        row, = [line.split() for line in names if line.endswith(b" __syntrel_atomic_words_v1")]
        return int(row[1], 16)

    sizes = out / "sizes.lsyn"
    sizes.write_text("""from std import atomic

function read_slot(slot: UInt[6]) -> UInt[64]:
    effects [io]
    return atomic.word(slot).load()

function zero() -> UInt[64]:
    effects [io]
    return read_slot(0)

function either(flag: Bool) -> UInt[64]:
    effects [io]
    var slot: UInt[6] = 4
    if flag:
        slot = 11
    return read_slot(slot)

function both() -> UInt[64]:
    effects [io]
    return read_slot(2) ^ read_slot(31)

function high() -> UInt[64]:
    effects [io]
    return read_slot(63)

function mixed(slot: UInt[6]) -> UInt[64]:
    effects [io]
    return zero() ^ read_slot(slot)
""")
    for fn, words in [("zero", 1), ("either", 12), ("both", 32), ("high", 64),
                      ("read_slot", 64), ("mixed", 64)]:
        obj = out / "sizes.o"
        subprocess.run([sys.argv[1], "emit-object", sizes, fn, obj, "riscv64-none"], check=True)
        assert word_bytes(obj) == words * 8, (fn, word_bytes(obj))

    # Mixed COMMON sizes must merge to the larger bank in both link orders.
    # wait_turn only uses slots 0 and 1. pass_turn also writes a dynamic
    # index starting at 63. Independent objects hand off through slot 0.
    ticket_source = (src / "tickets.lsyn").read_text()
    probe = out / "atomic_probe.lsyn"
    # Two independent roots use the same lock tag as the live serving
    # counter. Locking and releasing must leave its nonzero value intact.
    ticket_source += """
function check_lock(ticket: UInt[64]) -> Bool:
    effects [io]
    match atomic.try_lock::[Serving](0):
        case Some(unexpected):
            with take unexpected:
                return false
        case None:
            pass
    match atomic.try_lock::[Serving]():
        case Some(guard):
            with take guard:
                return atomic.named::[Serving]().load() == ticket
        case None:
            return false
"""
    probe.write_text(ticket_source.replace("            return true", """            if not check_lock(ticket):
                return false
            val marker = atomic.word(0)
            if marker.load() != ticket:
                return false
            val counter = atomic.word(1)
            val alias = counter
            if counter.exchange(18446744073709551615) != 0:
                return false
            if alias.fetch_add(1) != 18446744073709551615 or counter.load() != 0:
                return false
            if marker.compare_exchange(ticket + 1, 0) != ticket or marker.load() != ticket:
                return false
            return true""").replace("    return atomic.named::[Serving]().compare_exchange", """    if not check_lock(ticket):
        return false
    match (63 - ticket).try_as::[UInt[6]]():
        case Ok(slot):
            atomic.word(slot).store(ticket + 7)
            if atomic.word(slot).load() != ticket + 7:
                return false
        case Err(_):
            return false
    atomic.word(0).store(ticket + 1)
    return atomic.named::[Serving]().compare_exchange"""))
    for fn in ("wait_turn", "pass_turn"):
        subprocess.run([sys.argv[1], "emit-object", probe, fn, out / (fn + ".o"),
                        "riscv64-none", "--stack-guard", "--export", fn], check=True)
        assert atomic_symbols(out / (fn + ".o"), lock_prefix) == {"kernel::tickets::Serving": 8}
    assert word_bytes(out / "wait_turn.o") == 16
    assert word_bytes(out / "pass_turn.o") == 512
    smp_images(8, *([identity] * 25))
    names = subprocess.check_output(["llvm-nm", "-S", kernel]).splitlines()
    bank, = [line.split() for line in names if line.endswith(b" __syntrel_atomic_words_v1")]
    assert int(bank[0], 16) % 64 == 0 and int(bank[1], 16) == 512 and bank[2].lower() == b"b", bank
    assert not subprocess.check_output(["llvm-nm", "-u", kernel])
    smp_boot(8, [(i if i < 8 else None, b"E", i + 1) for i in range(25)])
    objects = [fn + ".o" for group in build_elf.SMP_KERNEL.values() for fn in group]
    build_elf.link(out, "virt.ld", ["smp.o", *reversed(objects), "tick.o", "process_row.o"], "kernel.elf")
    assert word_bytes(kernel) == 512
    smp_boot(8, [(i if i < 8 else None, b"E", i + 1) for i in range(25)])
    # Keep the name Serving in two different modules. Mutating mailbox
    # state must not release or corrupt the ticket lock. Recompile only
    # the publisher under another filename, keeping its module identity.
    invalid = out / "invalid_ipi.lsyn"
    mailbox = (src / "ipi.lsyn").read_text()
    assert mailbox.count("function publish_job(") == 1
    invalid.write_text(mailbox.replace("function publish_job(", "function publish_checked(") + """
struct Serving:
    tag: Bool

function publish_job(hart: UInt[64], online: UInt[64], pid: UInt[64], total: UInt[64], sender: UInt[64]) -> Bool:
    effects [io]
    if riscv_virt.signal_hart(4095) or riscv_virt.signal_hart(18446744073709551615):
        return false
    val isolated = atomic.named::[Serving]()
    if isolated.exchange(pid) != pid - 1:
        return false
    if publish_checked(online, online, pid, total, sender):
        return false
    if publish_checked(hart, online, 0, total, sender):
        return false
    if publish_checked(hart, online, total + 1, total, sender):
        return false
    if not publish_checked(hart, online, pid, total, sender):
        return false
    if publish_checked(hart, online, pid, total, sender):
        return false
    if publish_checked(hart, online, pid - 1, total, sender):
        return false
    return isolated.load() == pid
""")
    subprocess.run([sys.argv[1], "emit-object", invalid, "publish_job", out / "publish_job.o",
                    "riscv64-virt", "--stack-guard", "--export", "publish_job"], check=True)
    smp_images(8, *([identity] * 25))
    names = subprocess.check_output(["llvm-nm", "-S", kernel]).splitlines()
    assert atomic_symbols(kernel, lock_prefix) == {"kernel::tasks::Uart": 8, "kernel::tickets::Serving": 8}
    assert atomic_symbols(kernel, word_prefix) == {
        "kernel::tickets::NextTicket": 8, "kernel::tickets::Serving": 8,
        "kernel::mailbox::Published": 64, "kernel::mailbox::Serving": 8}
    ranges = sorted((int(line.split()[0], 16), int(line.split()[1], 16)) for line in names
                    if line.split()[-1].startswith((b"__syntrel_atomic_words_v1", lock_prefix)))
    assert len(ranges) == 7 and all(address % 64 == 0 for address, _ in ranges)
    assert all(a + size <= b for (a, size), (b, _) in zip(ranges, ranges[1:]))
    smp_boot(8, [(i if i < 8 else None, b"E", i + 1) for i in range(25)])

    # Feed the actual serial port. A new task on a recycled slot must
    # never acquire the previous PID's right to consume console input.
    reader = src / "input.lsyn"
    for parallel in (False, True):
        build_elf.build(out, reader, reader, sys.argv[1], [reader], results=True, smp=parallel)
        cases = [(1, b"", 256), (1, b"\x00", 0), (1, b"\xff", 255), (1, b"AZ", 65),
                 (2, b"B", 66), (3, b"C", 67), (None, b"D", 256)]
        for owner, data, expected in cases:
            if owner != 1:
                build_elf.queue_images(out, 1, results=True, reader=owner)
                build_elf.embed(out, results=True, smp=parallel)
            result = subprocess.run(["qemu-system-riscv64", "-machine", "virt",
                                     "-smp", "2" if parallel else "1", "-m", "128M",
                                     "-bios", "none", "-display", "none", "-monitor", "none",
                                     "-serial", "stdio", "-nic", "none", "-kernel", kernel],
                                    input=data, capture_output=True, timeout=10)
            assert result.returncode == 0, result
            _, *rows = result.stdout.splitlines()
            assert len(rows) == 3, result
            for pid, row in enumerate(rows, 1):
                tag, ident, slot, kind, value, _ = row.split()
                assert tag == b"P" and int(ident, 16) == pid and kind == b"E", result
                assert int(value, 16) == (expected if pid == owner else 256), result

    # PID 2 passes a forged PID in a0 before PID 1 gets to the UART.
    # It must see 256 and leave the pending byte for the legitimate owner.
    spoof = variant("spoof", start.replace("_user:", """_user:
    li a0, 1
    li a7, 4
    ecall
    mv a1, a0
    li a0, 0
    li a7, 1
    ecall
    unimp"""))
    smp_images(2, first.read_bytes(), spoof)
    gate = (src / "smp.S").read_text()
    assert gate.count("    call user_read") == 1
    link_probe(gate.replace("    call user_read", """    li t1, 1
    bne t0, t1, peer_read
    la t1, peer_done
wait_read:
    ld t2, 0(t1)
    beqz t2, wait_read
    fence r, rw
    call user_read
    j resume_irq
peer_read:
    call user_read
    la t1, peer_done
    li t2, 1
    amoswap.d.rl zero, t2, (t1)""") + "\n.section .bss\n.balign 8\npeer_done: .zero 8\n")
    smp_boot(2, [(0, b"E", 65), (1, b"E", 256)], serial=b"A")


    # A rejected queue entry consumes its PID. Neither the replacement in
    # the same slot nor an earlier process may acquire its input rights.
    image = first.read_bytes()
    smp_images(2, image, image, image[:32], image, reader=3)
    records = [(0, b"E", 256), (1, b"E", 256), (None, b"R", 13), (None, b"E", 256)]
    smp_boot(2, records, status=16, serial=b"Z")
    smp_images(2, image, image, image[:32], image, reader=4)
    smp_boot(2, records[:-1] + [(None, b"E", 90)], status=16, serial=b"Z")

    # Exercise the CLI and its validation before it can modify a build.
    command = [sys.executable, "-B", src / "build_elf.py", out, "--cli", sys.argv[1],
               "--smp", "--first", reader, "--second", reader, "--next", reader]
    for owner, expected in [("3", 65), ("none", 256)]:
        subprocess.run([*command, "--stdin", owner], check=True)
        assert all(path.read_bytes() == image for path in (first, second, out / "queued_0.elf"))
        smp_boot(2, [(0, b"E", 256), (1, b"E", 256), (None, b"E", expected)], serial=b"A")
    saved = kernel.read_bytes(), (out / "queue.inc").read_bytes()
    for args in [["0"], ["-1"], ["4"], ["1.5"], ["1\n.equ X,1"], ["none", "--stdin", "1"]]:
        invalid = subprocess.run([*command, "--stdin", *args], capture_output=True)
        assert invalid.returncode == 2 and b"--stdin" in invalid.stderr, invalid
        assert (kernel.read_bytes(), (out / "queue.inc").read_bytes()) == saved

    # The reader is queued. A full ring must leave the fourth byte for
    # the wraparound refill, even if an extra poll is explicitly requested.
    buffered = out / "buffered.lsyn"
    burst = (src / "buffered_input.lsyn").read_text()
    pop = "        match buffer.pop():"
    assert burst.count(pop) == 1
    buffered.write_text(burst.replace(pop, """        if buffer.full() and riscv_virt.user_fill(inout buffer) != 0:
            return 0
        match buffer.pop():"""))
    subprocess.run([sys.argv[1], "emit-object", buffered, "program", out / "burst.o",
                    "riscv64-virt", "--stack-guard", "--export", "program"], check=True)
    fifo = variant("burst", start, "burst.o")
    smp_images(2, fifo, fifo, fifo, reader=3)
    for payload in (b"", b"\x00", b"ABCD", b"\xff\x00\x80\x01", b"123456"):
        expected = (len(payload[:4]) << 32) | int.from_bytes(payload[:4], "big")
        smp_boot(2, [(0, b"E", 0), (1, b"E", 0), (None, b"E", expected)], serial=payload)

    # Invalid requests consume nothing. A one-byte batch has zero padding,
    # even with all other user registers left uncontrolled by the caller.
    raw = variant("batch", start.replace("_user:", """_user:
    li a7, 5
    li a0, 0
    ecall
    bnez a0, 1f
    li a0, 8
    ecall
    bnez a0, 1f
    li a0, -1
    ecall
    bnez a0, 1f
    li a0, 1
    ecall
    mv a1, a0
    li a0, 0
    li a7, 1
    ecall
1:  unimp"""))
    smp_images(2, raw, raw)
    smp_boot(2, [(0, b"E", (1 << 56) | 255), (1, b"E", 0)], serial=b"\xff")
    smp_images(2, raw, raw, reader=None)
    smp_boot(2, [(0, b"E", 0), (1, b"E", 0)], serial=b"A")

    # Supply a deterministic always-ready device. Each request restarts
    # at byte zero. A 10-slot ring must issue exactly two calls (7 + 3).
    driver = out / "ready.lsyn"
    impl = (src / "tasks.lsyn").read_text()
    read = "        match riscv_virt.try_read_byte():"
    pos = impl.rindex(read)
    driver.write_text(impl[:pos] + impl[pos:].replace(read, """        val data = Array::[UInt[8], 7](0, 255, 128, 1, 2, 3, 254)
        match data.get(count):""", 1))
    subprocess.run([sys.argv[1], "emit-object", driver, "console_input", out / "console_input.o",
                    "riscv64-virt", "--stack-guard", "--export", "console_input"], check=True)
    buffered.write_text("""from std import ring, riscv_virt

function program() -> UInt[64]:
    effects [io]
    var buffer = ring.queue(array.fill(0 as UInt[8], 10))
    if riscv_virt.user_fill(inout buffer) != 10 or riscv_virt.user_fill(inout buffer) != 0:
        return 0
    val expected = Array::[UInt[8], 10](0, 255, 128, 1, 2, 3, 254, 0, 255, 128)
    var i: UInt[64] = 0
    while i < 10:
        if buffer.pop() != Some(expected[i]):
            return 0
        i += 1
    return i
""")
    subprocess.run([sys.argv[1], "emit-object", buffered, "program", out / "batch.o",
                    "riscv64-virt", "--stack-guard", "--export", "program"], check=True)
    packed = variant("packed", start, "batch.o")
    smp_images(2, packed, identity)
    counted = gate.replace("    call user_read", """    li t1, 5
    bne a7, t1, corrupt
    la t1, batches
    li t2, 1
    amoadd.d zero, t2, (t1)
    call user_read""").replace("drained:", """drained:
    la t1, batches
    ld t1, 0(t1)
    li t2, 2
    bne t1, t2, corrupt""")
    link_probe(counted + "\n.section .bss\n.balign 8\nbatches: .zero 8\n")
    smp_boot(2, [(0, b"E", 10), (1, b"E", 2)])
