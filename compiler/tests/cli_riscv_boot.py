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
    trap = root / "trap.o"

    def assemble(path):
        run("llvm-mc", "-triple=riscv64-unknown-none-elf", "-mattr=+m,+a,+c,+zicsr,+zifencei",
            "-filetype=obj", path, "-o", start)

    def emit(source, function, obj, *options):
        report = run(cli, "emit-object", source, function, obj, "riscv64-virt", *options, "--report")
        symbol = b"syntrel_entry_as_fault" if options else b"syntrel_entry"
        assert b"entry\t" + symbol + b"\n" in report
        assert b"undefined" not in report and b"runtime" not in report

    def link():
        run("ld.lld", "-m", "elf64lriscv", "--no-relax", "--no-undefined", "-static",
            "-T", src / "virt.ld", start, page, trap, "-o", image)
        assert not run("llvm-nm", "-u", image)
        symbols = {name: int(address, 16) for address, _, name in
                   (line.split() for line in run("llvm-nm", "--defined-only", image).decode().splitlines())}
        assert symbols["syntrel_entry"] != symbols["syntrel_entry_as_fault"]
        for vector in ("trap_entry", "nested_trap", "park"):
            assert symbols[vector] % 4 == 0
        assert symbols["trap_stack_top"] % 16 == 0
        assert symbols["trap_stack_top"] - symbols["trap_stack_bottom"] == 16384
        assert symbols["trap_stack_bottom"] >= symbols["stack_top"]
        return symbols

    def execute(status, uart):
        p = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", "1", "-m", "128M",
                            "-bios", "none", "-display", "none", "-monitor", "none", "-serial", "stdio",
                            "-nic", "none", "-kernel", image], capture_output=True, timeout=10)
        assert (p.returncode, p.stdout) == (status, uart), p

    def boot(source, status, uart):
        emit(source, "boot", page)
        link()
        execute(status, uart)

    assemble(src / "start.S")
    emit(src / "trap.lsyn", "fault", trap, "--export", "fault")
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

    # Trigger real traps before entry. The ECALL case deliberately discards sp.
    emit(src / "pages.lsyn", "boot", page)
    template = (src / "start.S").read_text()
    injected = root / "injected.S"

    def inject(insn, prelude="", nested=False, exhausted=False):
        text = template.replace("    call syntrel_entry\n",
                                f"    {prelude}\nfault_site:\n    {insn}\n    call syntrel_entry\n")
        if nested:
            text = text.replace("    call syntrel_entry_as_fault", "    ecall")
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
