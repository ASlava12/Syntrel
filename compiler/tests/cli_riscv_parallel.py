"""One checked Syntrel call per RV64 hart, with private stacks and a joined report."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = sys.argv[1]
src = Path(__file__).resolve().parents[2] / "examples/kernel/riscv64"
tools = ("llvm-mc", "llvm-nm", "ld.lld", "qemu-system-riscv64")
missing = [tool for tool in tools if not shutil.which(tool)]
if missing:
    print("Missing tools:", ", ".join(missing))
    sys.exit(77)


def run(*cmd):
    return subprocess.check_output(cmd, timeout=15)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    image = root / "parallel.elf"
    objects = []
    for fn in ("partial", "report"):
        obj = root / (fn + ".o")
        objects.append(obj)
        report = run(cli, "emit-object", src / "parallel.lsyn", fn, obj, "riscv64-virt",
                     "--stack-guard", "--export", fn, "--report")
        assert b"runtime" not in report and b"undefined" not in report, report
        fields = dict(line.split(b"\t") for line in report.splitlines())
        assert 0 < int(fields[b"stack_frame_bytes"]) < 16384 - 48

    source = (src / "parallel.S").read_text()

    def build(workers, count, text=source):
        start = root / "start.o"
        subprocess.run(["llvm-mc", "-triple=riscv64-unknown-none-elf", "-mattr=+m,+a,+c,+zicsr,+zifencei",
                        f"--defsym=HARTS={workers}", f"--defsym=ITEMS={count}",
                        "-filetype=obj", "-o", start], input=text.encode(), check=True, timeout=10)
        run("ld.lld", "-m", "elf64lriscv", "--no-relax", "--no-undefined", "-static",
            "-T", src / "virt.ld", start, *objects, "-o", image)
        assert not run("llvm-nm", "-u", image)
        s = {name: int(address, 16) for address, _, name in
             (line.split() for line in run("llvm-nm", "--defined-only", image).decode().splitlines())}
        assert s["initialized"] + 8 <= s["bss_start"] <= s["arrived"]
        assert s["done"] + workers * 8 <= s["report_args"] == s["sums"] - 16
        assert s["sums"] + 64 <= s["worker_stacks"] and s["worker_stacks"] % 16 == 0
        assert s["worker_stacks_end"] - s["worker_stacks"] == workers * 16384
        assert s["worker_stacks_end"] <= s["bss_end"]

    def boot(harts, status=0, expected=b""):
        p = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", str(harts),
                            "-m", "128M", "-bios", "none", "-display", "none", "-monitor", "none",
                            "-serial", "stdio", "-nic", "none", "-kernel", image],
                           capture_output=True, timeout=15)
        assert (p.returncode, p.stdout) == (status, expected), p

    for workers, count in [(n, 100003) for n in range(1, 9)] + [(4, 0), (8, 3), (1, 1000000)]:
        build(workers, count)
        low = 1
        sums = []
        for left in range(workers, 0, -1):
            high = low + (count + 1 - low + left - 1) // left
            sums.append(sum(range(low, high)))
            low = high
        assert sum(sums) == count * (count + 1) // 2
        expected = (" ".join(f"{n:016x}" for n in [*sums, sum(sums)]) + "\n").encode()
        boot(workers, expected=expected)
        if workers == 3:
            boot(4, expected=expected)  # one unconfigured hart stays parked
        if workers == 8:
            boot(8, expected=expected)

    # Only one secondary gets an invalid floor. No partial report can escape.
    build(4, 99, source.replace("    call syntrel_entry_stack_as_partial", """
    li t0, 2
    bne s0, t0, 1f
    mv a7, sp
1:  call syntrel_entry_stack_as_partial"""))
    boot(4, 6)
    build(4, 99, source.replace("    ld t0, 0(s2)", "    sd zero, 0(s2)\n    ld t0, 0(s2)", 1))
    boot(4, 1)
    build(2, 99)
    boot(1, 3)
    # Stop one worker after the barrier and shorten only the join timeout.
    stalled = source.replace("    la t0, done", "    bnez s0, park\n    la t0, done", 1)
    build(2, 99, stalled.replace("li t4, 100000000", "li t4, 1000000"))
    boot(2, 5)
    # Check that a corrupted partial is rejected before the first UART byte.
    build(4, 99, source.replace("    la a0, report_args", "    la t0, sums\n    sd zero, 8(t0)\n    la a0, report_args"))
    boot(4, 1)
