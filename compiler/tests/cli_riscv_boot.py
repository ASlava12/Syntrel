"""Boot the freestanding page example on a single QEMU virt hart."""
from pathlib import Path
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
    run("llvm-mc", "-triple=riscv64-unknown-none-elf", "-mattr=+m,+a,+c,+zicsr,+zifencei",
        "-filetype=obj", src / "start.S", "-o", start)

    def boot(source, status, uart):
        report = run(cli, "emit-object", source, "boot", page, "riscv64-virt", "--report")
        assert b"entry\tsyntrel_entry\n" in report and b"undefined" not in report and b"runtime" not in report
        run("ld.lld", "-m", "elf64lriscv", "--no-relax", "--no-undefined", "-static",
            "-T", src / "virt.ld", start, page, "-o", image)
        assert not run("llvm-nm", "-u", image)
        p = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", "1", "-m", "128M",
                            "-bios", "none", "-display", "none", "-monitor", "none", "-serial", "stdio",
                            "-nic", "none", "-kernel", image], capture_output=True, timeout=10)
        assert (p.returncode, p.stdout) == (status, uart), p

    boot(src / "pages.lsyn", 0, b"S\n")
    original = (src / "pages.lsyn").read_text()
    for expression, status, uart in [
        ("address >> 13", 1, b")\n"),  # wrong page, valid byte
        ("address >> 4", 1, b""),     # out of range, no partial write
        ("address << 63", 2, b""),    # checked arithmetic failure
    ]:
        bad = root / "bad.lsyn"
        bad.write_text(original.replace("address >> 12", expression))
        boot(bad, status, uart)
