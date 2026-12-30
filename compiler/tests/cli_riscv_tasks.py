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
    for name in ("work", "schedule", "report", "fault", "stacks"):
        source = src / {"fault": "trap.lsyn", "stacks": "stacks.lsyn"}.get(name, "tasks.lsyn")
        obj = root / (name + ".o")
        report = run(cli, "emit-object", source, name, obj, "riscv64-virt",
                     "--stack-guard", "--export", name, "--report")
        assert f"entry\tsyntrel_entry_stack_as_{name}\n".encode() in report
        assert b"runtime" not in report and b"undefined" not in report
        objects.append(obj)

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
        assert symbols["work_begin"] <= symbols["syntrel_entry_stack_as_work"] < symbols["work_end"]
        # Instruction-count time keeps preemption independent of host speed.
        p = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", "1",
                            "-icount", "shift=3", "-m", "128M", "-bios", "none", "-display",
                            "none", "-monitor", "none", "-serial", "stdio", "-nic", "none",
                            "-kernel", image], capture_output=True, timeout=10)
        assert p.returncode == expected_status, p
        if expected_status:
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
        bad = template.replace("    beq t1, t2, same_task", f"""
    beq t1, t2, same_task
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
