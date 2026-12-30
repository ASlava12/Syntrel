"""Count guest instructions inside write_source on QEMU TCG, including the ABI."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

src = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("cli", nargs="?", default="syntrel")
parser.add_argument("--input-offset", type=int, choices=range(8), default=0)
parser.add_argument("--output-offset", type=int, choices=range(8), default=0)
options = parser.parse_args()
cli = options.cli
# Each row has ten packed arguments followed by the two expected words.
valid = [0, 4096, 0, 1, 1239, 1239, 0x100000, 0x8000000000000100, 0x40401, 0x40801]
cases = {
    "one_page": valid + [1, 4096],
    "two_pages": [0, 4096, 4095, 2, 1239, 2263] + valid[6:] + [1, 8191],
    "wrong_satp": valid[:7] + [0] + valid[8:] + [0, 0],
    "wrong_parent": valid[:8] + [0x40801, 0x40401, 0, 0],
    "wrong_first": valid[:4] + [0] + valid[5:] + [1, 0],
    "wrong_last": valid[:5] + [0] + valid[6:] + [1, 0],
}
start = f"""
.section .text.start,"ax"
.globl _start
_start:
    la sp, stack_top
    addi sp, sp, -48
    la s0, inputs
    la s1, inputs_end
next_case:
    mv a0, s0
    li a1, 80
    addi s2, sp, {8 + options.output_offset}
    li t0, -1
    sb t0, -1(s2)
    sb t0, 16(s2)
    mv a2, s2
    li a3, 16
    li a4, 65536
    li a5, 16
    addi a6, sp, 32
    la a7, stack_bottom
    call syntrel_entry_stack
returned:
    bnez a0, fail
    lw t0, 32(sp)
    bnez t0, fail
    li t1, -1
    lb t0, -1(s2)
    bne t0, t1, fail
    lb t0, 16(s2)
    bne t0, t1, fail
    addi t2, s0, 80
    addi t3, s0, 96
compare_bytes:
    lbu t0, 0(s2)
    lbu t1, 0(t2)
    bne t0, t1, fail
    addi s2, s2, 1
    addi t2, t2, 1
    bne t2, t3, compare_bytes
    addi s0, s0, 96
    bne s0, s1, next_case
    li t0, 0x5555
    j finish
fail:
    li t0, 0x13333
finish:
    li t1, 0x100000
    sw t0, 0(t1)
park:
    j park
.section .rodata
.balign 8
    .zero {options.input_offset}
inputs:
"""


def run(*args):
    return subprocess.run(args, stdout=subprocess.PIPE, check=True, timeout=20).stdout.decode()


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    asm, obj, code, image, log = (root / f for f in ("start.S", "start.o", "code.o", "bench.elf", "trace"))
    asm.write_text(start + "".join(".quad " + ", ".join(map(hex, row)) + "\n"
                                  for row in cases.values()) + "inputs_end:\n")
    run(cli, "emit-object", src / "memory.lsyn", "write_source", code, "riscv64-virt", "--stack-guard")
    run("llvm-mc", "-triple=riscv64-unknown-none-elf", "-mattr=+m,+a,+c", "-filetype=obj", asm, "-o", obj)
    run("ld.lld", "-m", "elf64lriscv", "--no-relax", "--no-undefined", "-static",
        "-T", src / "virt.ld", obj, code, "-o", image)
    symbols = {name: int(addr, 16) for addr, _, name in
               (line.split() for line in run("llvm-nm", "--defined-only", image).splitlines())}
    run("qemu-system-riscv64", "-machine", "virt", "-bios", "none", "-display", "none",
        "-serial", "none", "-monitor", "none", "-nic", "none", "-kernel", image,
        "-accel", "tcg,one-insn-per-tb=on", "-d", "exec,nochain", "-D", log)
    # One instruction per translation block. Count entry through ret, excluding
    # the harness call, result checks, and startup code.
    counts = []
    count = None
    for line in log.read_text().splitlines():
        match = re.match(r"Trace .*?\[[0-9a-f]+/([0-9a-f]+)/", line)
        if not match:
            if line.startswith("Trace "):
                raise RuntimeError("Unknown QEMU trace format")
            continue
        pc = int(match[1], 16)
        if pc == symbols["syntrel_entry_stack"]:
            if count is not None:
                raise RuntimeError("Missing return from write_source")
            count = 0
        if count is not None:
            if pc == symbols["returned"]:
                counts.append(count)
                count = None
            else:
                count += 1
    if len(counts) != len(cases) or count is not None:
        raise RuntimeError("Incomplete QEMU instruction trace")
    for name, total in zip(cases, counts):
        print(f"{name}\t{total}")
