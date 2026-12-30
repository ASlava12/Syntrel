"""Timer-preempt two independent Syntrel computations on one QEMU hart."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = sys.argv[1]
src = Path(__file__).resolve().parents[2] / "examples/kernel/riscv64"
missing = [tool for tool in ("llvm-mc", "llvm-nm", "ld.lld", "qemu-system-riscv64")
           if not shutil.which(tool)]
if missing:
    print("Missing tools:", ", ".join(missing))
    sys.exit(77)


def run(*args):
    return subprocess.check_output(args, timeout=15)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    image = root / "tasks.elf"
    objects = []
    for name in ("work", "schedule", "report", "completion", "descriptors", "write_source", "console", "console_input", "fault", "stacks"):
        source = src / {"fault": "trap.lsyn", "stacks": "stacks.lsyn"}.get(name, "tasks.lsyn")
        if name in ("write_source", "descriptors"):
            source = src / "memory.lsyn"
        obj = root / (name + ".o")
        report = run(cli, "emit-object", source, name, obj, "riscv64-virt",
                     "--stack-guard", "--export", name, "--report")
        assert f"entry\tsyntrel_entry_stack_as_{name}\n".encode() in report
        assert b"runtime" not in report and b"undefined" not in report
        objects.append(obj)

    # The linker must never expose an unrelated kernel object such as network.o.
    decoy = root / "network.o"
    subprocess.run(["llvm-mc", "-triple=riscv64-unknown-none-elf", "-filetype=obj", "-o", decoy],
                   input=b".text\nkernel_only: ret\n.section .rodata\nprivate_data: .quad 1\n",
                   check=True, timeout=10)
    objects.append(decoy)
    template = (src / "tasks.S").read_text()

    def boot(text, expected_status=0, prefix=b"", markers=(b"AB", b"BA")):
        asm = root / "tasks.S"
        asm.write_text(text)
        start = root / "tasks.o"
        run("llvm-mc", "-I", src, "-triple=riscv64-unknown-none-elf",
            "-mattr=+m,+a,+c,+zicsr,+zifencei", "-filetype=obj", asm, "-o", start)
        run("ld.lld", "-m", "elf64lriscv", "--no-relax", "--no-undefined", "-static",
            "-T", src / "virt.ld", start, *objects, "-o", image)
        assert not run("llvm-nm", "-u", image)
        symbols = {name: int(address, 16) for address, _, name in
                   (line.split() for line in run("llvm-nm", "--defined-only", image).decode().splitlines())}
        assert symbols["stack_top"] <= symbols["pool_base"] < symbols["pool_limit"] <= symbols["trap_stack_bottom"]
        assert symbols["contexts"] % 16 == 0
        assert symbols["contexts_end"] - symbols["contexts"] == 2 * 272
        assert symbols["pool_base"] % 4096 == 0
        assert symbols["tables_base"] % 4096 == 0
        assert symbols["tables_end"] - symbols["tables_base"] == 6 * 4096
        assert symbols["pool_limit"] <= symbols["tables_base"] < symbols["tables_end"] <= symbols["trap_stack_bottom"]
        for key in ("user_begin", "user_end", "user_data_begin", "user_data_end"):
            assert symbols[key] % 4096 == 0
        assert symbols["user_begin"] == symbols["task_start"] < symbols["work_begin"]
        assert symbols["work_end"] <= symbols["user_end"] <= symbols["user_data_begin"]
        assert symbols["user_data_begin"] < symbols["user_data_end"] <= symbols["bss_start"]
        assert symbols["work_begin"] <= symbols["syntrel_entry_stack_as_work"] < symbols["work_end"]
        assert symbols["kernel_only"] >= symbols["user_end"]
        assert symbols["private_data"] >= symbols["user_data_end"]
        # Instruction-count time keeps preemption independent of host speed.
        p = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", "1",
                            "-icount", "shift=3", "-m", "128M", "-bios", "none", "-display",
                            "none", "-monitor", "none", "-serial", "stdio", "-nic", "none",
                            "-kernel", image], capture_output=True, timeout=10)
        assert p.returncode == expected_status, p
        if expected_status not in (0, 9, 10, 11):
            assert p.stdout == prefix, p
            return
        assert p.stdout[:-68] in [prefix + m for m in markers] and p.stdout.endswith(b"\n"), p
        return [int(field, 16) for field in p.stdout[-68:].split()]

    # Reverse the relative durations so each task must finish last once.
    for a, b in [(2000003, 3000007), (1500007, 500003)]:
        first, second, n, m = boot(template.replace("2000003", str(a)).replace("3000007", str(b)))
        assert first == sum(i ^ 17 for i in range(a)), first
        assert second == sum(i ^ 93 for i in range(b)), second
        assert n >= 2 and m >= 2, (n, m)

    # Only change the arguments passed to Syntrel. The mapping loop
    # still sees the valid constants, so rejection must precede it.
    setup = (src / "sv39.inc").read_text()
    for bad in ("USER_BOTTOM + 1", "USER_TOP", "USER_BOTTOM - 0x200000"):
        changed = setup.replace("li t0, USER_BOTTOM", f"li t0, {bad}")
        assert changed != setup
        boot(template.replace('.include "sv39.inc"', changed), 12)

    # Only the common virtual range can be resumed, never a physical alias.
    for slot in (0, 1):
        for bad_sp in ("la t1, pool_limit", "li t1, USER_BOTTOM", "li t1, USER_TOP - 8"):
            boot(template.replace("    li t1, USER_TOP", f"""
    li t1, USER_TOP
    li t2, {slot}
    bne s0, t2, sp_ready
    {bad_sp}
sp_ready:""", 1), 6)
    boot(template.replace("li a4, 8192", "li a4, 0"), 7)
    # Invalid selections must not become indexes or resume a non-runnable slot.
    for index in (1, 2):
        bad = template.replace("check_switch:", f"""
check_switch:
    beq t1, t2, valid_initial_choice
    sd zero, 8(t0)
    li t1, {index}
valid_initial_choice:
""")
        boot(bad, 7)

    # Keep one full page between live stacks. Check every byte after switching.
    marker = """
    li t4, 0x5aa5a55a
mark_gap:
    sd t4, 0(t2)
    addi t2, t2, 8
    bltu t2, t3, mark_gap
"""
    verify = """
    la t0, task_bounds
    ld t2, 8(t0)
    ld t3, 16(t0)
    sub t4, t3, t2
    li t5, 4096
    bne t4, t5, fail
    li t4, 0x5aa5a55a
verify_gap:
    ld t5, 0(t2)
    bne t4, t5, fail
    addi t2, t2, 8
    bltu t2, t3, verify_gap
"""
    marked = template.replace("    # Build immutable Sv39", marker + "    # Build immutable Sv39")
    marked = marked.replace("all_done:\n", "all_done:\n" + verify)
    assert boot(marked)[2] >= 2
    boot(marked.replace("verify_gap:\n", "    sd zero, 0(t2)\nverify_gap:\n"), 1, prefix=b"AB")
    # Too few pages, a misaligned input and a corrupt overlapping allocation.
    boot(template.replace(".zero 33 * 4096", ".zero 32 * 4096"), 8)
    boot(template.replace("    la t0, pool_base", "    la t0, pool_base\n    addi t0, t0, 1"), 8)
    boot(template.replace("    ld t3, 16(t0)", "    mv t3, t2"), 8)

    # Corrupted machine context or PMP readback must stop before mret.
    boot(template.replace("li t1, 128", "li t1, 0x1880"), 12)
    boot(template.replace("csrw pmpaddr3, t3", "csrw pmpaddr3, t2"), 12)

    boot(template.replace("csrw pmpaddr7, a5", "csrw pmpaddr7, a4"), 12)
    boot(template.replace("csrw satp, a0", "csrw satp, zero"), 12)
    root_load = "ld t1, 32(sp)\n    sd t1, 0(t0)"
    assert template.count(root_load) == 1
    boot(template.replace(root_load, "sd zero, 0(t0)"), 12)

    # Deliver a fault in one U slot after real timer switches. The peer must
    # finish and report the exact checksum. Both slots run the same RX code.
    short = template.replace("2000003", "30007").replace("3000007", "50021")
    totals = [sum(i ^ seed for i in range(50021)) for seed in (17, 93)]
    # Keep distinct integer register patterns live across timer interrupts.
    # x8 identifies the slot, x30 is scratch and x31 counts down.
    regs = [i for i in range(1, 30) if i not in (2, 8)]
    probe = ["task_start:", "    slli x30, s0, 4", "    sub sp, sp, x30"]
    probe += [f"    addi x{i}, s0, {i * 32}" for i in regs]
    probe += ["    li x31, 200000", "spin:", "    addi x31, x31, -1", "    bnez x31, spin", "spin_end:"]
    for i in regs:
        probe += [f"    addi x30, s0, {i * 32}", f"    bne x{i}, x30, lost_register"]
    probe += ["    slli x30, s0, 4", "    add sp, sp, x30", "    li x30, USER_TOP",
              "    beq sp, x30, intact", "lost_register:", "    unimp", "intact:"]
    stress = short.replace("task_start:", "\n".join(probe))
    stress = stress.replace("save_context:", """
save_context:
    ld t0, 256(sp)
    la t1, spin
    bltu t0, t1, outside_spin
    la t1, spin_end
    bgeu t0, t1, outside_spin
    la t0, spun
    ld t1, 0(t0)
    li t2, 1
    sll t2, t2, s0
    or t1, t1, t2
    sd t1, 0(t0)
outside_spin:""")
    stress = stress.replace("all_done:", """
all_done:
    la t0, spun
    ld t1, 0(t0)
    li t2, 3
    bne t1, t2, fail""")
    stress += "\n.section .bss\n.balign 8\nspun: .zero 8\n"
    assert boot(stress)[:2] == [
        sum(i ^ 17 for i in range(30007)), totals[1]]

    for slot, instruction, cause in [
        (0, "la t0, pool_limit; ld t1, -8(t0)", 13),
        (1, "la t0, pool_base; sd zero, 0(t0)", 15),
        (0, "la t0, pool_base; li t1, 65536; add t0, t0, t1; sd zero, 0(t0)", 15),
        (0, "la t0, state; ld t1, 0(t0)", 13),
        (0, "la t0, contexts; ld t1, 16(t0)", 13),
        (1, "la t0, contexts; sd t1, 256(t0)", 15),
        (0, "la t0, task_start; sw zero, 0(t0)", 15),
        (0, "la t0, user_data_begin; sd zero, 0(t0)", 15),
        (0, "li t0, 0x10000000; sb zero, 0(t0)", 15),
        (0, "li t0, 0x10000000; lbu t1, 0(t0)", 13),
        (0, "jr sp", 12),
        (0, "la t0, choose_task; jr t0", 12),
        (0, "la t0, tables_base; ld t1, 0(t0)", 13),
        (0, "la t0, pool_base; ld t1, 0(t0)", 13),
        (0, "ld t0, -8(s1)", 13),
        (1, "li t0, USER_TOP; sd zero, 0(t0)", 15),
        (0, "csrr t0, satp", 2),
        (0, "csrw pmpcfg0, zero", 2),
        (0, "li a7, 42", 8),
        (0, "li a0, 40", 8),
        (0, "li sp, 0; j .", (1 << 63) | 7),
    ]:
        probe = f"""
    li t0, {slot}
    bne s0, t0, skip_probe
    {instruction}
skip_probe:
    ecall"""
        # The faulting slot is shorter. Require both tasks to still be ready
        # at the instant of the fault, independently of instruction timing.
        pair = short if not slot else template.replace("2000003", "50021").replace("3000007", "30007")
        pair = pair.replace("complete_task:", """complete_task:
    la t1, state
    ld t2, 0(t1)
    li t3, SLOT
    bne t2, t3, checked_peer
    ld t2, 8(t1)
    li t3, 3
    bne t2, t3, fail
checked_peer:""".replace("SLOT", str(slot)))
        result = boot(pair.replace("    ecall", probe), 8 + (1 << slot))
        assert result[slot] == cause and result[1 - slot] == totals[1 - slot], (instruction, result)
        assert min(result[2:]) >= 2, result
    assert boot(short.replace("    ecall", "    unimp"), 11)[:2] == [2, 2]

    # Both slots write at the same virtual address and observe their own
    # value after timer switches. Check physical backing from M-mode too.
    shared_va = short.replace("    li t0, 17", """
    li t0, USER_BOTTOM
    bne s1, t0, bad_alias
    addi t0, s0, 71
    sd t0, 0(s1)
    li t0, 17""").replace("    ld a1, 16(sp)", """
    ld t0, 0(s1)
    addi t1, s0, 71
    bne t0, t1, bad_alias
    ld a1, 16(sp)""").replace("    unimp", "bad_alias:\n    unimp")
    shared_va = shared_va.replace("all_done:", """all_done:
    la t0, task_bounds
    ld t1, 0(t0)
    ld t2, 16(t0)
    ld t1, 0(t1)
    ld t2, 0(t2)
    li t3, 71
    bne t1, t3, fail
    li t3, 72
    bne t2, t3, fail""")
    assert min(boot(shared_va)[2:]) >= 2

    # Raw requests exercise the kernel independently of the typed U wrapper.
    # Preserve the input registers other than a0 and resume after each ecall.
    def request(address, length, accepted):
        return f"""
    {address}
    li a1, {length}
    li a7, 2
    li t5, 12345
    ecall
    li t0, {accepted}
    bne a0, t0, bad_write
    li t0, {length}
    bne a1, t0, bad_write
    li t0, 12345
    bne t5, t0, bad_write
    li t0, 2
    bne a7, t0, bad_write
"""

    requests = """
    # The two fixed tasks have PIDs 1 and 2, regardless of the user registers.
    li a0, -1
    li a1, 123
    li a7, 3
    xori s0, s0, 1
    ecall
    xori s0, s0, 1
    addi t0, s0, 1
    bne a0, t0, bad_write
    li t0, 123
    bne a1, t0, bad_write
    li t0, 3
    bne a7, t0, bad_write
    bnez s0, normal_work
    li t0, 90
    sb t0, 0(s1)
    sb t0, -1(sp)
    li t0, 4064
    add t0, s1, t0
    li t1, 64
fill_payload:
    sb t1, 0(t0)
    addi t0, t0, 1
    addi t1, t1, -1
    bnez t1, fill_payload
"""
    for address, count in [
        ("mv a0, s1", 0), ("mv a0, s1", 65), ("mv a0, s1", -1),
        ("addi a0, s1, -1", 2), ("mv a0, sp", 1), ("addi a0, sp, -1", 2),
        ("li a0, -8", 16), ("la a0, state", 8), ("li a0, 0x10000000", 1),
        ("la a0, pool_limit; addi a0, a0, -8", 8),
    ]:
        requests += request(address, count, 0)
    requests += request("mv a0, s1", 1, 1)
    requests += request("addi a0, sp, -1", 1, 1)
    requests += request("li a0, 4064; add a0, s1, a0", 64, 64)
    requests += """
    j normal_work
bad_write:
    unimp
normal_work:
"""
    checked = short.replace("    addi sp, sp, -32\n    li t0, 17", requests + "    addi sp, sp, -32\n    li t0, 17")
    assert boot(checked, prefix=b"ZZ" + bytes(range(64, 0, -1)))[:2] == [sum(i ^ 17 for i in range(30007)), totals[1]]

    # Change only a captured parent or satp, leaving the active walk
    # untouched. Fail closed before the first byte, even on a bad request.
    for offset in (56, 64, 72):
        save = f"    sd t3, {offset}(sp)"
        start, write = checked.split("user_write:", 1)
        assert save in write
        damaged = write.replace(save, "    xori t3, t3, 1\n" + save, 1)
        boot(start + "user_write:" + damaged, 12)

    # Remove or change a leaf after boot. A two-page request must fail
    # without leaking its first half, even when only the last PTE is bad.
    split = "li a0, 4064; add a0, s1, a0"
    denied = "\n    bnez s0, normal_work\n" + request(split, 64, 0)
    denied += "\n    j normal_work\nbad_write:\n    unimp\nnormal_work:\n"
    # Exercise each flag, the PPN and reserved or extension bits.
    for index, mask in [(0, 1)] + [(1, 1 << bit) for bit in (*range(11), 54, 61, 63)]:
        corrupt = short.replace("    addi sp, sp, -32\n    li t0, 17",
                                denied + "    addi sp, sp, -32\n    li t0, 17")
        corrupt = corrupt.replace("roots_ready:", f"""
roots_ready:
    la t0, tables_base
    li t1, 8192 + ((USER_BOTTOM >> 12) & 511) * 8 + {index * 8}
    add t0, t0, t1
    ld t1, 0(t0)
    li t2, {mask}
    xor t1, t1, t2
    sd t1, 0(t0)
""")
        assert boot(corrupt)[:2] == [sum(i ^ 17 for i in range(30007)), totals[1]]

    # Check the compiled array layout and a dynamic count at the U/M boundary.
    client = root / "client.lsyn"
    client.write_text((src / "tasks.lsyn").read_text().replace(
        "    if not riscv_virt.user_put_byte(marker):", """
    var data = array.fill(marker, 64)
    data[0] = 60
    data[63] = 62
    if riscv_virt.user_write(data, seed + 64) != 0:
        return 0
    if riscv_virt.user_write(data, 64) != 64:"""))
    run(cli, "emit-object", client, "work", root / "work.o", "riscv64-virt",
        "--stack-guard", "--export", "work")
    a, b = [b"<" + c * 62 + b">" for c in (b"A", b"B")]
    assert boot(short, markers=(a + b, b + a))[:2] == [sum(i ^ 17 for i in range(30007)), totals[1]]
