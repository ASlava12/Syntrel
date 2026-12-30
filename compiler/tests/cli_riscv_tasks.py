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
    for name in ("work", "schedule", "report", "completion", "fault", "stacks"):
        source = src / {"fault": "trap.lsyn", "stacks": "stacks.lsyn"}.get(name, "tasks.lsyn")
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

    def boot(text, expected_status=0):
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
        assert symbols["pool_base"] % 4096 == 0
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
            assert p.stdout == b"", p
            return
        assert len(p.stdout) == 68 and p.stdout.endswith(b"\n"), p
        return [int(field, 16) for field in p.stdout.split()]

    # Reverse the relative durations so each task must finish last once.
    for a, b in [(2000003, 3000007), (1500007, 500003)]:
        first, second, n, m = boot(template.replace("2000003", str(a)).replace("3000007", str(b)))
        assert first == sum(i ^ 17 for i in range(a)), first
        assert second == sum(i ^ 93 for i in range(b)), second
        assert n >= 2 and m >= 2, (n, m)

    # A pointer into the other stack or a misaligned pointer cannot be resumed.
    boot(template.replace("ld t1, 24(t1)", "ld t1, 8(t1)"), 6)
    boot(template.replace("ld t1, 24(t1)", "ld t1, 16(t1)"), 6)
    boot(template.replace("ld t1, 24(t1)", "ld t1, 24(t1)\n    addi t1, t1, -8"), 6)
    boot(template.replace("li a4, 8192", "li a4, 0"), 7)
    # Invalid selections must not become indexes or resume a non-runnable slot.
    for index in (1, 2):
        bad = template.replace("check_switch:", f"""
check_switch:
    sd zero, 8(t0)
    li t1, {index}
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
    marked = template.replace("    # Construct the suspended", marker + "    # Construct the suspended")
    marked = marked.replace("all_done:\n", "all_done:\n" + verify)
    assert boot(marked)[2] >= 2
    boot(marked.replace("verify_gap:\n", "    sd zero, 0(t2)\nverify_gap:\n"), 1)
    # Too few pages, a misaligned input and a corrupt overlapping allocation.
    boot(template.replace(".zero 33 * 4096", ".zero 32 * 4096"), 8)
    boot(template.replace("    la t0, pool_base", "    la t0, pool_base\n    addi t0, t0, 1"), 8)
    boot(template.replace("    ld t3, 16(t0)", "    mv t3, t2"), 8)

    # Corrupted machine context or PMP readback must stop before mret.
    boot(template.replace("li t1, 128", "li t1, 0x1880"), 12)
    boot(template.replace("csrw pmpaddr3, t3", "csrw pmpaddr3, t2"), 12)

    # Deliver a fault in one U slot after real timer switches. The peer must
    # finish and report the exact checksum. Both slots run the same RX code.
    short = template.replace("2000003", "30007").replace("3000007", "50021")
    totals = [sum(i ^ seed for i in range(50021)) for seed in (17, 93)]
    for slot, instruction, cause in [
        (0, "la t0, pool_limit; ld t1, -8(t0)", 5),
        (1, "la t0, pool_base; sd zero, 0(t0)", 7),
        (0, "la t0, pool_base; li t1, 65536; add t0, t0, t1; sd zero, 0(t0)", 7),
        (0, "la t0, state; ld t1, 0(t0)", 5),
        (0, "la t0, task_start; sw zero, 0(t0)", 7),
        (0, "la t0, user_data_begin; sd zero, 0(t0)", 7),
        (0, "li t0, 0x10000000; sb zero, 0(t0)", 7),
        (0, "jr sp", 1),
        (0, "la t0, choose_task; jr t0", 1),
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
