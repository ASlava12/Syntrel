"""Boot the freestanding page example on QEMU virt and check secondary hart parking."""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

cli = sys.argv[1]
src = Path(__file__).resolve().parents[2] / "examples/kernel/riscv64"
tools = ["llvm-mc", "ld.lld", "llvm-nm", "qemu-system-riscv64"]
missing = [tool for tool in tools if not shutil.which(tool)]
if missing:
    print("Missing tools:", ", ".join(missing))
    sys.exit(77)


def run(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, timeout=15).stdout


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    start, page, image = (root / f for f in ("start.o", "page.o", "kernel.elf"))
    trap = root / "trap.o"
    timer = root / "timer.o"

    def assemble(path):
        run("llvm-mc", "-triple=riscv64-unknown-none-elf", "-mattr=+m,+a,+c,+zicsr,+zifencei",
            "-filetype=obj", path, "-o", start)

    def emit(source, function, obj, *options, unknown=None):
        report = run(cli, "emit-object", source, function, obj, "riscv64-virt", "--stack-guard", *options, "--report")
        symbol = b"syntrel_entry_stack" + (b"_as_" + options[1].encode() if options else b"")
        assert b"entry\t" + symbol + b"\n" in report
        assert b"undefined" not in report and b"runtime" not in report
        rows = dict(line.split(b"\t") for line in report.splitlines())
        assert rows[b"abi"] == b"syntrel_entry_stack"
        frame = int(rows[b"stack_frame_bytes"])
        assert frame > 0 and frame % 16 == 0
        if unknown:
            assert rows[b"stack_unknown"] == unknown
            assert rows[b"stack_unknown_origin"] == b"ir"
            chain = rows[b"stack_unknown_path"].split(b" -> ")
            assert chain[:2] == [b"ABI", b"boot"], chain
            if unknown == b"recursive call":
                assert chain[-1] in chain[1:-1], chain
            else:
                assert chain[-1] in (b"boot", b"apply"), chain
            assert b"stack_path" not in rows and b"stack_path_origin" not in rows
            assert b"stack_reserve_bytes" not in rows and b"stack_path_bytes" not in rows
        else:
            assert not any(key.startswith(b"stack_unknown") for key in rows)
            depth = int(rows[b"stack_machine_depth"])
            peak = int(rows[b"stack_path_bytes"])
            assert depth >= 1 and peak > 0 and peak % 16 == 0
            assert rows[b"stack_path_origin"] in (b"object", b"ir")
            path = rows[b"stack_path"]
            assert path.startswith(b"ABI (") and b"lang.fn." not in path, path
            sizes = re.findall(rb"\((\d+) B( max)?\)", path)
            assert sum(int(size) for size, _ in sizes) == peak
            assert all(int(size) == frame for size, fallback in sizes if fallback)
            if source.name == "nested.lsyn":
                assert b" -> boot (" in path and b" -> plus (0 B)" in path, path
            assert int(rows[b"stack_reserve_bytes"]) == peak + 2 * frame
        return frame, int(rows.get(b"stack_reserve_bytes", 0))

    def link(script=src / "virt.ld"):
        run("ld.lld", "-m", "elf64lriscv", "--no-relax", "--no-undefined", "-static",
            "-T", script, start, page, trap, timer, "-o", image)
        assert not run("llvm-nm", "-u", image)
        assert b".stack_sizes\0" not in image.read_bytes()
        symbols = {name: int(address, 16) for address, _, name in
                   (line.split() for line in run("llvm-nm", "--defined-only", image).decode().splitlines())}
        assert len({symbols["syntrel_entry_stack" + suffix] for suffix in ("", "_as_fault", "_as_tick")}) == 3
        for vector in ("trap_entry", "nested_trap", "park"):
            assert symbols[vector] % 4 == 0
        assert symbols["trap_stack_top"] % 16 == 0
        assert symbols["trap_stack_top"] - symbols["trap_stack_bottom"] == 16384
        assert symbols["trap_stack_bottom"] >= symbols["stack_top"]
        return symbols

    def execute(status, uart, harts=1):
        p = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", str(harts), "-m", "128M",
                            "-bios", "none", "-display", "none", "-monitor", "none", "-serial", "stdio",
                            "-nic", "none", "-kernel", image], capture_output=True, timeout=10)
        assert (p.returncode, p.stdout) == (status, uart), p

    def boot(source, status, uart):
        emit(source, "boot", page)
        link()
        execute(status, uart)

    assemble(src / "start.S")
    emit(src / "trap.lsyn", "fault", trap, "--export", "fault")
    emit(src / "timer.lsyn", "tick", timer, "--export", "tick")
    boot(src / "pages.lsyn", 0, b"S\n")
    for harts in (2, 4, 8):
        execute(0, b"S\n", harts)

    # A single UART line alone could mean the boot hart beat the others
    # to the shutdown device. In a separate image require every secondary
    # to reach park before hart zero can initialize either stack or BSS.
    probe = root / "probe.S"
    probe.write_text((src / "start.S").read_text().replace(
        "    la t0, trap_stack_top", """    csrr t0, mhartid
    bnez t0, fail
    la t1, parked_mask
    li t2, 254
wait_parked:
    ld t0, 0(t1)
    bne t0, t2, wait_parked
    la t0, trap_stack_top""", 1).replace("park:\n", """park:
    csrr t0, mhartid
    li t1, 1
    sll t1, t1, t0
    la t2, parked_mask
    amoor.d zero, t1, (t2)
""", 1) + """
.section .data,"aw"
.balign 8
parked_mask:
    .dword 0
""")
    assemble(probe)
    link()
    execute(0, b"S\n", 8)
    assemble(src / "start.S")
    original = (src / "pages.lsyn").read_text()
    for expression, status, uart in [
        ("address >> 13", 1, b")\n"),  # wrong page, valid byte
        ("address >> 4", 1, b""),     # out of range, no partial write
        ("address << 63", 2, b""),    # checked arithmetic failure
    ]:
        bad = root / "bad.lsyn"
        bad.write_text(original.replace("address >> 12", expression))
        boot(bad, status, uart)

    # Trigger real traps before entry. The ECALL case deliberately discards sp.
    emit(src / "pages.lsyn", "boot", page)
    template = (src / "start.S").read_text()
    injected = root / "injected.S"

    # In pages.boot the first UART store is step 24. A later exhausted
    # budget must leave that byte visible. Check SYNTREL_STEP_LIMIT too.
    for budget, uart in [(23, b""), (24, b"S")]:
        probe = template.replace("    li a4, 65536", f"    li a4, {budget}")
        probe = probe.replace("    bnez a0, error", "    li t0, 2\n    bne a0, t0, fail\n    j error")
        injected.write_text(probe)
        assemble(injected)
        link()
        execute(2, uart)

    def inject(insn, prelude="", nested=False, exhausted=False):
        text = template.replace("    call syntrel_entry_stack\n",
                                f"    {prelude}\nfault_site:\n    {insn}\n    call syntrel_entry_stack\n")
        if nested:
            text = text.replace("    call syntrel_entry_stack_as_fault", "    ecall")
        if exhausted:
            text = text.replace("li a4, 1048576", "li a4, 0")
        injected.write_text(text)
        assemble(injected)
        return link()["fault_site"]

    # An unmapped address above 4 GiB also checks mtval is not truncated.
    address = 0x1234567890
    for insn, prelude, cause, detail in [
        ("ecall", "li sp, 0", 11, 0),
        (".word 0", "", 2, 0),
        ("ld t3, 0(t2)", f"li t2, {address}", 5, address),
        ("sd t3, 0(t2)", f"li t2, {address}", 7, address),
    ]:
        pc = inject(insn, prelude)
        execute(3, f"T {cause:016x} {pc:016x} {detail:016x}\n".encode())
    inject("ecall", exhausted=True)
    execute(4, b"")
    inject("ecall", nested=True)
    execute(5, b"")

    # Reuse scratch between array reads and replacements, even inside a
    # loop. The original value must survive the updates. Leave room for
    # spills but reject a separate 256-byte stack slot per access.
    slots = root / "slots.lsyn"
    slots.write_text("""function boot(address: UInt[64]) -> UInt[64]:
    val index = address & 31
    var data = array.fill(address >> 12, 32)
    val original = data
    var i: UInt[64] = 0
    while i < 3:
        data[index + i] = data[index + i] + i
        i += 1
    val a = data[index + 1]
    val b = data[index + 2]
    if a != 84 or b != 85 or original[index + 2] != 83:
        return 0
    return data[index]
""")
    def assemble_at_reserve(reserve, program=template):
        site = "    la a7, stack_bottom\n    call syntrel_entry_stack"
        assert program.count(site) == 1
        injected.write_text(program.replace(site, f"    li a7, {reserve}\n    sub a7, sp, a7\n    call syntrel_entry_stack"))
        assemble(injected)

    frame, reserve = emit(slots, "boot", page)
    assert frame <= 1024, frame
    # The small ABI wrapper should cost less than the array frame.
    assert 3 * frame <= reserve < 4 * frame
    assemble_at_reserve(reserve)
    link()
    execute(0, b"")

    # Forward a misaligned packed array through a call. Include the last
    # word and a trailing argument to catch incorrect offsets or truncation.
    unpack = root / "unpack.lsyn"
    reader = """function read(data: Array[UInt[64], 80], i: UInt[64]) -> UInt[64]:
    return data[i] + data[79] - data[0]

function boot(data: Array[UInt[64], 80], i: UInt[64]) -> UInt[64]:
    return read(data, i)
"""
    unpack.write_text(reader)
    frame, _ = emit(unpack, "boot", page)
    assert frame <= 1024, frame

    def packed(index, size, status, depth=16, site=0, prefix="", shift=1):
        body = template.replace("    mv a0, sp\n    li a1, 8\n",
                                f"    la a0, words\n    li a1, {size}\n")
        body = body.replace("    li a5, 16", f"    li a5, {depth}")
        # Unaligned diagnostic output with sentinel bytes on both sides.
        # Check the nested reader's site separately from the caller's.
        body = body.replace("    addi a6, sp, 16", """    li t0, -1
    sd t0, 16(sp)
    addi a6, sp, 17""", 1)
        expected = 0xffffff00000000ff | (site << 8)
        body = body.replace("    call syntrel_entry_stack\n", f"""    call syntrel_entry_stack
    ld t0, 16(sp)
    li t1, {expected:#x}
    bne t0, t1, fail
""", 1)
        if status:
            body = body.replace("    bnez a0, error", f"    li t0, {status}\n    bne a0, t0, fail\n    j error")
        injected.write_text(body + f"""
.section .rodata
.balign 8
    .zero {shift}
words:
    {prefix}
    .quad 0x100000002
    .zero 8 * 38
    .quad 80
    .zero 8 * 39
    .quad 0x100000005
    .quad {index}
""")
        assemble(injected)
        link()
        execute(2 if status else 0, b"")

    packed(39, 648, 0)
    packed(39, 647, 4)
    packed(39, 649, 4)
    packed(80, 648, 22, site=1)
    packed(39, 648, 3, depth=1, site=9)

    # The array address depends on the active variant, even with the
    # same pointer to the packed input. Check both possible alignments.
    unpack.write_text(reader.replace("boot(data:", "boot(tag: Option[UInt[24]], data:")
                      .replace("    return read(data, i)", """    if tag.value_or(7) != 7:
        return 0
    return read(data, i)"""))
    emit(unpack, "boot", page)
    for shift in (0, 1, 4):
        packed(39, 652, 0, prefix=".long 0", shift=shift)
        packed(39, 655, 0, prefix=".long 1\n    .byte 7, 0, 0", shift=shift)
    packed(39, 652, 4, prefix=".long 2")
    packed(39, 654, 4, prefix=".long 1\n    .byte 7, 0, 0")

    # Fixed layouts may decode arrays first, but the original offsets
    # and validation of preceding sub-byte integers must still hold.
    unpack.write_text(reader.replace("boot(data:", "boot(tag: UInt[7], data:")
                      .replace("    return read(data, i)", """    if tag != 7:
        return 0
    return read(data, i)"""))
    emit(unpack, "boot", page)
    packed(39, 649, 0, prefix=".byte 7", shift=7)
    packed(39, 649, 0, prefix=".byte 7", shift=0)
    packed(39, 649, 4, prefix=".byte 135", shift=7)

    # Split the same bytes across two inputs, starting at the threshold.
    # The second array must neither alias the first nor include the index.
    unpack.write_text("""function boot(a: Array[UInt[64], 16], b: Array[UInt[64], 64], i: UInt[64]) -> UInt[64]:
    if i == b.length():
        return b.get(i).value_or(83)
    return b.get(i).value_or(0) + b[63] - a[0]
""")
    emit(unpack, "boot", page)
    packed(23, 648, 0)
    packed(64, 648, 0)

    # A local update must keep ordinary array value semantics.
    unpack.write_text(reader.replace("    return read(data, i)", """    var copy = data
    copy[i] = 81
    if read(copy, i) != 84:
        return 0
    return read(data, i)"""))
    emit(unpack, "boot", page)
    packed(39, 648, 0)

    # Short packed words have independent alignment checks for the two
    # buffers. Exercise the sign bit and check every byte, including guards.
    unpack.write_text("""function boot(a: Int[64], b: UInt[64]) -> (Int[64], UInt[64]):
    return (a, b)
""")
    emit(unpack, "boot", page)
    def check_words(src_shift, dst_shift, *, input_size=16, output_size=16, budget=65536, status=0):
        setup = f"""    la a0, packed_input
    li a1, {input_size}
    la a2, packed_output
    li a3, {output_size}
    li a4, {budget}
"""
        check = f"""    li t0, {status}
    bne a0, t0, fail
    la t0, packed_output
    la t1, expected
    li t2, 18
compare_packed:
    lbu t3, -1(t0)
    lbu t4, 0(t1)
    bne t3, t4, fail
    addi t0, t0, 1
    addi t1, t1, 1
    addi t2, t2, -1
    bnez t2, compare_packed
"""
        words = ".quad 0x8102030405060708, 0xfedcba9876543210"
        body = template[:template.index("    mv a0, sp")] + setup + template[template.index("    li a5, 16"):]
        body = body[:body.index("    li t0, 40")] + check + body[body.index("    li t0, 0x5555"):]
        injected.write_text(body + f"""
.section .data
.balign 8
    .zero {src_shift}
packed_input:
    {words}
.balign 8
    .zero {7 + dst_shift}
    .byte 0xab
packed_output:
    .zero 16
    .byte 0xcd
expected:
    .byte 0xab
    {words if status == 0 else '.zero 16'}
    .byte 0xcd
""")
        assemble(injected)
        link()
        execute(0, b"")

    for src_shift, dst_shift in [(0, 0), (0, 7), (1, 0), (3, 5)]:
        check_words(src_shift, dst_shift)
    check_words(0, 0, input_size=15, status=4)
    check_words(0, 0, output_size=15, status=4)
    check_words(7, 0, budget=0, status=2)
    check_words(0, 3, budget=0, status=2)

    # Give a nested call exactly the reserve from its own object report.
    nested = root / "nested.lsyn"
    nested.write_text("""function plus(x: UInt[64]) -> UInt[64]:
    return x + 1

function pair(x: UInt[64]) -> UInt[64]:
    return plus(plus(x))

function boot(address: UInt[64]) -> UInt[64]:
    return pair(address >> 12) - 2
""")
    frame, reserve = emit(nested, "boot", page)
    assert 2 * frame < reserve < 65536 - 32
    assemble_at_reserve(reserve)
    link()
    execute(0, b"")

    # Resolve both possible callbacks through a join and a local parameter.
    # Run both branches with the same bound, plus an underflow in dec.
    callback = root / "callback.lsyn"
    choice = """function inc(x: UInt[64]) -> UInt[64]:
    return x + 1

function dec(x: UInt[64]) -> UInt[64]:
    var data = array.fill(x, 32)
    data[x & 31] = x - 1
    return data[x & 31]

function apply(f: (UInt[64]) -> UInt[64] effects [], x: UInt[64]) -> UInt[64]:
    return f(x)

function boot(x: UInt[64]) -> UInt[64]:
    var f: (UInt[64]) -> UInt[64] effects [] = inc
    if (x & 1) == 0:
        f = dec
    return apply(f, x >> 12) + 1
"""
    callback.write_text(choice)
    frame, reserve = emit(callback, "boot", page)
    assert frame >= 256 and reserve >= 3 * frame
    for argument, status in [(0x53000, 0), (0x51001, 0), (0, 2)]:
        assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {argument}"))
        link()
        execute(status, b"")

    # A recursive candidate still invalidates the static bound.
    callback.write_text(choice.replace("    var data = array.fill(x, 32)",
                                       "    if x > 0:\n        return dec(x - 1) + 1\n    var data = array.fill(x, 32)"))
    emit(callback, "boot", page, unknown=b"recursive call")

    # All successful returns of a factory flow into the callback site.
    factory = choice[:choice.index("function boot")] + """function choose(x: UInt[64]) -> (UInt[64]) -> UInt[64] effects []:
    if (x & 1) == 0:
        return dec
    return inc

function boot(x: UInt[64]) -> UInt[64]:
    return apply(choose(x), x >> 12) + 1
"""
    callback.write_text(factory)
    for source in (callback, src / "callbacks.lsyn", src / "handlers.lsyn", src / "dispatch.lsyn"):
        frame, reserve = emit(source, "boot", page)
        assert frame >= 256 and reserve >= 3 * frame
        cases = [(0x53000, 0), (0x51001, 0), (0, 2)]
        if source.name == "dispatch.lsyn":
            cases.extend([(0x53002, 0), (0x53003, 0)])  # Disabled and None
        for argument, status in cases:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {argument}"))
            link()
            execute(status, b"")

    # A failed factory must stop before calling its returned value. Both
    # callbacks would succeed at this input, but the subtraction fails.
    callback.write_text(factory.replace("if (x & 1) == 0:", "if x - 340000 == 0:"))
    _, reserve = emit(callback, "boot", page)
    assemble_at_reserve(reserve)
    link()
    execute(2, b"")

    # A direct read traps out of range, get returns None instead.
    for entry in ("boot", "poll"):
        frame, reserve = emit(src / "table.lsyn", entry, page)
        assert frame >= 256 and reserve >= 3 * frame
        for argument, status in [(0x53000, 0), (0x51001, 0), (0, 2),
                                 (0x53002, 2 if entry == "boot" else 0)]:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {argument}"))
            link()
            execute(status, b"")

    # Sparse mask 5 cannot reach the large frame at slot 2. Mask 7 can.
    reserves = []
    for entry, args in [("boot", (0x53000, 0x51001, 0x53002, 0x53004, 0x51005)),
                        ("full", (0x52002, 0x51005))]:
        _, reserve = emit(src / "masked_table.lsyn", entry, page)
        reserves.append(reserve)
        for arg in args:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
            link()
            execute(0, b"")
    assert reserves[0] < reserves[1], reserves

    # Both the join and the loop rule out audit. Replacing the loop
    # backedge makes audit reachable on the second iteration only.
    masked = src / "masked_table.lsyn"
    callback.write_text(masked.read_text().replace("var slot = x & 1", "var slot = x & 5").replace(
        "slot ^= 4", "slot = x & 2"))
    limits = []
    for source, entry, args in [(masked, "joined", (0x53002, 0x51008, 0x5100c)),
                                (masked, "cycle", (0x53000, 0x4f001)),
                                (callback, "cycle", (0x52002,))]:
        _, reserve = emit(source, entry, page)
        limits.append(reserve)
        for arg in args:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
            link()
            execute(0, b"")
    assert max(limits[:2]) < limits[2], limits

    # The indirect branch passes 2, adding audit alongside the direct calls.
    callback.write_text(masked.read_text().replace("    return dispatch((x & 4) | 1, x >> 12)",
        """    val fn: (UInt[64], UInt[64]) -> UInt[64] effects [] = dispatch
    return fn(2, x >> 12)"""))
    limits = []
    for source, args in [(masked, (0x53002, 0x51001, 0x51008, 0x5100c)),
                         (callback, (0x53002, 0x52008))]:
        _, reserve = emit(source, "through", page)
        limits.append(reserve)
        for arg in args:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
            link()
            execute(0, b"")
    assert limits[0] < limits[1], limits

    # A second return can admit audit, including through a relay.
    callback.write_text(masked.read_text().replace("    return (x & 4) | 1", "    return x & 7"))
    limits = []
    for source, args in [(masked, (0x53002, 0x51001, 0x51008, 0x5100c)),
                         (callback, (0x53002, 0x5200a))]:
        _, reserve = emit(source, "returned", page)
        limits.append(reserve)
        for arg in args:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
            link()
            execute(0, b"")
    assert limits[0] < limits[1], limits

    # The widened selector can reach audit in one or two indirect steps.
    callback.write_text(masked.read_text().replace("        select = odd_slot", "        select = raw_slot"))
    for entry in ("indirect", "chained"):
        limits = []
        for source, args in [(masked, (0x53000, 0x53004, 0x51008, 0x5100c)),
                             (callback, (0x53004, 0x5200a))]:
            _, reserve = emit(source, entry, page)
            limits.append(reserve)
            for arg in args:
                assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
                link()
                execute(0, b"")
        assert limits[0] < limits[1], limits

    # Identical indirect targets, but only the wider argument admits audit.
    callback.write_text(masked.read_text().replace("return send(x & 5,", "return send(x & 7,"))
    limits = []
    for source, args in [(masked, (0x53000, 0x51001, 0x53008, 0x5100d)),
                         (callback, (0x52002, 0x5200a))]:
        _, reserve = emit(source, "delegated", page)
        limits.append(reserve)
        for arg in args:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
            link()
            execute(0, b"")
    assert limits[0] < limits[1], limits

    # A handler passed through either sender needs the same reserve.
    _, reserve = emit(src / "forwarded.lsyn", "boot", page)
    for arg, status in [(0x53000, 0), (0x51001, 0), (0x53008, 0), (0x51009, 0), (8, 2)]:
        assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
        link()
        execute(status, b"")

    for entry, cases in [("boot", [(0x53000, 0), (0x51001, 0), (0, 2)]),
                         ("checked", [(0x51001, 0), (0x53002, 0)])]:
        _, reserve = emit(src / "wrapped.lsyn", entry, page)
        for arg, status in cases:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
            link()
            execute(status, b"")

    # A wrapped call can pass a different handler or index than the direct call.
    source = masked.read_text()
    numeric = (source[:source.index("function boot")] +
               source[source.index("function dispatch"):source.index("function route")] + """function other(slot: UInt[64], n: UInt[64]) -> UInt[64]:
    return n + 1

type Handler = (UInt[64], UInt[64]) -> UInt[64] effects []
distinct type Wrapped = Handler

function boot(x: UInt[64]) -> UInt[64]:
    if (x & 8) == 0:
        return dispatch(x & 5, x >> 12)
    var initial: Handler = dispatch
    if (x & 16) != 0:
        initial = other
    val send = Wrapped(initial) as Handler
    return send(x & 7, x >> 12)
""")
    source = (src / "forwarded.lsyn").read_text()
    higher = source[:source.index("function boot")] + """type Sender = (Handler, UInt[64]) -> UInt[64] effects []
distinct type Wrapped = Sender

function boot(x: UInt[64]) -> UInt[64]:
    if (x & 8) == 0:
        return apply(inc, x >> 12) + 1
    var initial: Sender = apply
    if (x & 16) != 0:
        initial = relay
    val send = Wrapped(initial) as Sender
    return send(dec, x >> 12) + 1
"""
    for program, args in [(numeric, (0x53000, 0x5200a, 0x5201a)),
                          (higher, (0x51000, 0x53008, 0x53018))]:
        callback.write_text(program)
        _, reserve = emit(callback, "boot", page)
        for arg in args:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
            link()
            execute(0, b"")

        # Select the same pair via an explicit table instead of a branch.
        kind, pair = ("Handler", "dispatch, other") if program == numeric else ("Sender", "apply, relay")
        callback.write_text(program[:program.index("    var initial:")] +
                            f"    val choices: Array[{kind}, 2] = Array({pair})\n" +
                            "    val initial = choices[(x >> 4) & 1]\n" +
                            program[program.index("    val send = Wrapped"):])
        _, reserve = emit(callback, "boot", page)
        for arg in args:
            assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {arg}"))
            link()
            execute(0, b"")

    # The forwarder's callback argument flows through its return
    # into the array even when the forwarder is selected indirectly.
    callback.write_text(choice[:choice.index("function boot")] + """function forwarder(f: (UInt[64]) -> UInt[64] effects []) -> (UInt[64]) -> UInt[64] effects []:
    return f

function boot(x: UInt[64]) -> UInt[64]:
    val forward: ((UInt[64]) -> UInt[64] effects []) -> (UInt[64]) -> UInt[64] effects [] effects [] = forwarder
    val first: (UInt[64]) -> UInt[64] effects [] = dec
    var items = array.fill(first, 2)
    items[1] = forward(inc)
    return apply(items[x & 1], x >> 12) + 1
""")
    _, reserve = emit(callback, "boot", page)
    for argument in (0x53000, 0x51001):
        assemble_at_reserve(reserve, template.replace("li t0, 0x53000", f"li t0, {argument}"))
        link()
        execute(0, b"")

    # Keep logical call depth independent of the actual byte limit. A checked
    # addition after each call prevents tail recursion from erasing the frames.
    recursive = root / "recursive.lsyn"
    recursive.write_text("""function descend(n: UInt[64]) -> UInt[64]:
    if n == 0:
        return 0
    return descend(n - 1) + 1

function boot(address: UInt[64]) -> UInt[64]:
    return descend(address >> 12)
""")
    frame, _ = emit(recursive, "boot", page, unknown=b"recursive call")
    deep = template.replace("li a5, 16", "li a5, 256")
    injected.write_text(deep)
    assemble(injected)
    link()
    execute(0, b"")

    def limited(available, *, invalid=None, site="untouched"):
        # Fill and verify the whole 256-byte strip below the permitted stack.
        # The entry stub must also leave the site untouched on early rejection.
        setup = f"""
    li t0, {available}
    sub s0, sp, t0
    addi t0, s0, -256
    li t1, -1
    sw t1, 16(sp)
fill_strip:
    sd t1, 0(t0)
    addi t0, t0, 8
    bne t0, s0, fill_strip
    {invalid or 'mv a7, s0'}
"""
        check_site = {"untouched": "li t2, -1\n    bne t1, t2, fail",
                      "wrapper": "bnez t1, fail",
                      "recursive": "blez t1, fail"}[site]
        verify = f"""
    addi t0, s0, -256
    li t1, -1
check_strip:
    ld t2, 0(t0)
    bne t1, t2, fail
    addi t0, t0, 8
    bne t0, s0, check_strip
    lw t1, 16(sp)
    {check_site}
"""
        injected.write_text(deep.replace("    la a7, stack_bottom\n    call syntrel_entry_stack\n", setup + "    call syntrel_entry_stack\n")
                            .replace("stack_failed:\n", "stack_failed:\n" + verify))
        assemble(injected)
        link()
        execute(6, b"")

    limited(0)
    limited(2 * frame - 1)
    limited(0, invalid="li a7, 0")
    limited(0, invalid="li a7, -1")
    limited(2 * frame, site="wrapper")
    limited(8 * frame, site="recursive")

    # The emergency stack has its own bound, independent of the main stack.
    injected.write_text(template.replace("    call syntrel_entry_stack\n", "    ecall\n")
                        .replace("    la a7, trap_stack_bottom", "    mv a7, sp"))
    assemble(injected)
    link()
    execute(6, b"")

    # Keep MTIE set but MIE clear until MTIP is pending. This places the first
    # interrupt precisely before resume_here, including with compressed code.
    emit(src / "pages.lsyn", "boot", page)
    regs = [n for n in range(1, 32) if n != 2]
    seed = "\n".join(f"    li x{n}, {100 + n}" for n in regs)
    trash = "\n".join(f"    li x{n}, -1" for n in regs)
    snapshot = "\n".join(f"    sd x{n}, {8*n}(sp)" for n in regs if n != 5)
    verify = "\n".join(f"    ld t0, {8*n}(sp)\n    li t1, {100+n}\n    bne t0, t1, fail" for n in regs)
    context = f"""
    addi sp, sp, -256
await_pending:
    csrr t0, mip
    andi t0, t0, 128
    beqz t0, await_pending
{seed}
    csrsi mstatus, 8
resume_here:
    sd t0, 40(sp)
    csrrci t0, mstatus, 8
    andi t0, t0, 8
    beqz t0, fail
{snapshot}
    la t0, stack_top
    addi t0, t0, -256
    bne sp, t0, fail
    csrr t0, mscratch
    la t1, trap_stack_top
    bne t0, t1, fail
    la t0, timer_state
    ld t1, 0(t0)
    li t2, 1
    bne t1, t2, fail
{verify}
    addi sp, sp, 256
    csrsi mstatus, 8
"""
    clobber = f"""
    csrw mepc, zero
    li t0, 128
    csrc mstatus, t0
{trash}
"""
    probe = template.replace("    csrsi mstatus, 8\n", context, 1)
    probe = probe.replace("    ld t0, 256(sp)", clobber + "    ld t0, 256(sp)")
    injected.write_text(probe)
    assemble(injected)
    link()
    execute(0, b"S\n")

    # An exception inside the interrupt handler must take the fail-stop vector.
    injected.write_text(template.replace("    call timer_update\n    .endif", "    ecall\n    .endif"))
    assemble(injected)
    link()
    execute(5, b"")

    # A failed packed call must never be treated as a timer state update.
    injected.write_text(template.replace("    li a4, 4096", "    li a4, 0"))
    assemble(injected)
    link()
    execute(7, b"")

    # Force MTIP inside generated Syntrel code, then check the captured PC
    # against the linked range of page.o. The interrupted code must finish.
    script = root / "probe.ld"
    script.write_text((src / "virt.ld").read_text().replace(
        "KEEP(*(.text.start))", "KEEP(*(.text.start)) . = ALIGN(16); page_begin = .; "
        "*page.o(.text .text.*) page_end = .;"))
    interrupted = root / "interrupted.lsyn"
    interrupted.write_text(original.replace("    val number = frame(address)",
        "    val number = frame(address)\n    riscv_virt.set_timer(0)"))
    emit(interrupted, "boot", page)
    probe = template.replace("    call syntrel_entry_stack\n", """
    la t0, timer_state
    sd zero, 0(t0)
    sd zero, 8(t0)
    sd zero, 16(t0)
    li t0, 128
    csrw mie, t0
    csrsi mstatus, 8
    call syntrel_entry_stack
    csrci mstatus, 8
    la t0, timer_state
    ld t1, 16(t0)
    la t2, page_begin
    bltu t1, t2, fail
    la t2, page_end
    bgeu t1, t2, fail
""").replace("    .zero 16", "    .zero 24").replace("    sd t0, 256(sp)", """
    sd t0, 256(sp)
    la t1, timer_state
    sd t0, 16(t1)
    csrr t1, mstatus""")
    injected.write_text(probe)
    assemble(injected)
    link(script)
    execute(0, b"S\n")

    # Observe the actual compare register independently of the Syntrel driver.
    # A redundant delivery after disarming must not produce a third tick.
    emit(src / "pages.lsyn", "boot", page)
    injected.write_text(template.replace("    bne t2, t1, fail", """
    bne t2, t1, fail
    la a7, stack_bottom
    call timer_update
    la t0, timer_state
    ld t1, 0(t0)
    li t2, 2
    bne t1, t2, fail
    li t0, 0x02004000
    fence iorw, iorw
    ld t1, 0(t0)
    li t2, -1
    bne t1, t2, fail
""", 1))
    assemble(injected)
    link()
    execute(0, b"S\n")
