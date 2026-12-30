"""Count guest instructions or minimum Syntrel steps inside write_source or loader.validate on QEMU TCG, including the ABI."""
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
parser.add_argument("--loader", action="store_true", help="measure ELF validation and frame placement")
parser.add_argument("--steps", action="store_true", help="find minimum successful Syntrel step budget")
options = parser.parse_args()
cli = options.cli
# Rows contain packed input words followed by the expected output words.
if options.loader:
    source, function = "loader.lsyn", "validate"
    input_bytes, output_bytes = 113 * 8, 14 * 8
    # Two PT_LOAD segments, as in compiler/tests/fixtures/elf64.lsyn.
    header = [
        0x10102464c457f, 0, 0x100f30002, 0x80100000, 64, 0, 0x38004000000001, 2,
        0x500000001, 4096, 0x80100000, 0x80100000, 4096, 4096, 4096,
        0x400000001, 8192, 0x80110000, 0x80110000, 8, 8, 4096,
    ]
    low = 0x81000000
    inputs = header + [0] * 7 + [8200, low, low + 0x20000, 0]
    plan = [0x80100000, 4096, 4096, 8192, 8, 0, 0, 0, 0]

    def placed(base):
        return plan + [base, base + 4096, 0, base + 8192, base + 18 * 4096]

    # Read a nonzero third header and place 24 pages from the high end.
    rw = [0x600000001, 12288, 0x80120000, 0x80120000, 8, 8209, 4096]
    writable = header[:7] + [3] + header[8:] + rw + [12296, low, low + 0x20000, 1]
    base = low + 8 * 4096
    rw_plan = plan[:5] + [12288, 8, 8209, ((base + 8192) >> 2) | 0xd7,
                          base, base + 4096, base + 8192, base + 5 * 4096, base + 21 * 4096]
    cases = {
        "free_pool": inputs + [0] * 80 + placed(low),
        "last_extent": inputs + [0] * 78 + [low, low + 4096] + placed(low + 4096),
        "writable": writable + [0] * 80 + rw_plan,
        "bad_header": [0] + inputs[1:] + [0] * 80 + [0, 13] + [0] * 12,
        "bad_extent": inputs + [0] * 78 + [low + 1, low + 4096] + [0, 16] + [0] * 12,
    }
    # Leave a one-page hole between occupied pages, then enough space
    # for the complete image. Record order must not affect placement.
    for n in (1, 8, 20, 40):
        pool = inputs[:-2] + [low + 128 * 4096, 0]
        pages = list(range(n))
        orders = {"ordered": pages}
        if n > 1:
            orders["reverse"] = pages[::-1]
            orders["interleaved"] = pages[::2] + pages[1::2]
            orders["alternating"] = [p for i in range(n // 2) for p in (i, n - 1 - i)]
            # 13 is coprime to every table size here.
            orders["permuted"] = [(13 * i + 3) % n for i in pages]
        for name, order in orders.items():
            used = [low + (2 * i + edge) * 4096 for i in order for edge in (0, 1)]
            expected = placed(low + (2 * n - 1) * 4096)
            cases[f"{name}_{n}"] = pool + used + [0] * (80 - len(used)) + expected

    # Eight occupied pages after each hole, permuted across all 40 slots.
    # No hole can hold the compact 19-page kernel allocation.
    for name, gaps, segments, assignment in [
        ("backtrack", [17, 15, 15, 14, 12], [6, 7, 3], [1, 1, 2, 0, 2]),
        ("exact", [16, 3, 1, 1, 1], [1, 1, 1], [2, 3, 4, 0, 1]),
        ("no_fit", [17, 4, 2, 2, 2], [1, 3, 2], None),
    ]:
        rx, ro, data = segments
        h, w = header.copy(), rw.copy()
        h[7] = 3
        h[12] = h[13] = rx * 4096
        h[16] = (1 + rx) * 4096
        h[19] = h[20] = ro * 4096
        w[1] = (1 + rx + ro) * 4096
        w[5] = data * 4096
        cursor, holes, records = low, [], []
        for length in gaps:
            end = cursor + length * 4096
            holes.append((cursor, end))
            cursor = end
            for _ in range(8):
                records.append((cursor, cursor + 4096))
                cursor += 4096
        used = [x for i in range(40) for x in records[(13 * i + 3) % 40]]
        for direction in (0, 1):
            expected = [0, 15] + [0] * 12
            if assignment:
                edges = [hole[direction] for hole in holes]
                starts = []
                for index, pages in zip(assignment, segments + [16, 3]):
                    starts.append(edges[index] - direction * pages * 4096)
                    edges[index] += (1 - 2 * direction) * pages * 4096
                expected = [h[3], 4096, h[12], h[16], h[19], w[1], w[4], w[5],
                            (starts[2] >> 2) | 0xd7] + starts
            cases[f"{name}_{direction}"] = h + w + [w[1] + 8, low, cursor, direction] + used + expected
else:
    source, function = "memory.lsyn", "write_source"
    input_bytes, output_bytes = 80, 16
    valid = [0, 4096, 0, 1, 1239, 1239, 0x100000, 0x8000000000000100, 0x40401, 0x40801]
    cases = {
        "one_page": valid + [1, 4096],
        "two_pages": [0, 4096, 4095, 2, 1239, 2263] + valid[6:] + [1, 8191],
        "wrong_satp": valid[:7] + [0] + valid[8:] + [0, 0],
        "wrong_parent": valid[:8] + [0x40801, 0x40401, 0, 0],
        "wrong_first": valid[:4] + [0] + valid[5:] + [1, 0],
        "wrong_last": valid[:5] + [0] + valid[6:] + [1, 0],
    }

stride = input_bytes + output_bytes
if any(len(row) * 8 != stride for row in cases.values()):
    raise ValueError("Invalid benchmark row size")
site = output_bytes + 16
frame = (site + 4 + 15) & ~15
budget = 524288 if options.loader else 65536
init = limited = narrow = ""
set_budget = f"li a4, {budget}"
if options.steps:
    # First verify the real kernel budget. Only step exhaustion (status 2)
    # with a source site may narrow the lower bound.
    init = f"""
    li s3, 0
    li s4, {budget}
    mv s5, s4
retry:"""
    set_budget = "mv a4, s5"
    limited = f"""
    li t0, 2
    bne a0, t0, check_success
    lw t0, {site}(sp)
    beqz t0, fail
    bgeu s5, s4, fail
    addi s3, s5, 1
    j narrow
check_success:"""
    narrow = """
    mv s4, s5
narrow:
    beq s3, s4, report
    add s5, s3, s4
    srli s5, s5, 1
    j retry
report:
    # Emit six decimal digits via the virt UART.
    li t0, 0x10000000
    li t1, 100000
    li t2, 10
digit:
    divu t3, s4, t1
    remu s4, s4, t1
    addi t3, t3, 48
tx:
    lbu t4, 5(t0)
    andi t4, t4, 32
    beqz t4, tx
    sb t3, 0(t0)
    divu t1, t1, t2
    bnez t1, digit"""
start = f"""
.section .text.start,"ax"
.globl _start
_start:
    la sp, stack_top
    addi sp, sp, -{frame}
    la s0, inputs
    la s1, inputs_end
next_case:{init}
    mv a0, s0
    li a1, {input_bytes}
    addi s2, sp, {8 + options.output_offset}
    li t0, -1
    sb t0, -1(s2)
    sb t0, {output_bytes}(s2)
    mv a2, s2
    li a3, {output_bytes}
    {set_budget}
    li a5, 16
    addi a6, sp, {site}
    la a7, stack_bottom
    call syntrel_entry_stack
returned:{limited}
    bnez a0, fail
    lw t0, {site}(sp)
    bnez t0, fail
    li t1, -1
    lb t0, -1(s2)
    bne t0, t1, fail
    lb t0, {output_bytes}(s2)
    bne t0, t1, fail
    addi t2, s0, {input_bytes}
    addi t3, s0, {stride}
compare_bytes:
    lbu t0, 0(s2)
    lbu t1, 0(t2)
    bne t0, t1, fail
    addi s2, s2, 1
    addi t2, t2, 1
    bne t2, t3, compare_bytes{narrow}
    addi s0, s0, {stride}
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
    run(cli, "emit-object", src / source, function, code, "riscv64-virt", "--stack-guard")
    run("llvm-mc", "-triple=riscv64-unknown-none-elf", "-mattr=+m,+a,+c", "-filetype=obj", asm, "-o", obj)
    run("ld.lld", "-m", "elf64lriscv", "--no-relax", "--no-undefined", "-static",
        "-T", src / "virt.ld", obj, code, "-o", image)
    qemu = ["qemu-system-riscv64", "-machine", "virt", "-bios", "none", "-display", "none",
            "-monitor", "none", "-nic", "none", "-kernel", image]
    if options.steps:
        output = run(*qemu, "-serial", "stdio")
        if len(output) != 6 * len(cases) or not re.fullmatch("[0-9]+", output):
            raise RuntimeError(f"Invalid step counts {output!r}")
        counts = list(map(int, re.findall("[0-9]{6}", output)))
    else:
        run(*qemu, "-serial", "none", "-accel", "tcg,one-insn-per-tb=on",
            "-d", "exec,nochain", "-D", log)
        symbols = {name: int(addr, 16) for addr, _, name in
                   (line.split() for line in run("llvm-nm", "--defined-only", image).splitlines())}
        # One instruction per translation block. Count entry through ret, excluding
        # the harness call, result checks, and startup code.
        counts = []
        count = None
        with log.open() as trace:
            for line in trace:
                match = re.match(r"Trace .*?\[[0-9a-f]+/([0-9a-f]+)/", line)
                if not match:
                    if line.startswith("Trace "):
                        raise RuntimeError("Unknown QEMU trace format")
                    continue
                pc = int(match[1], 16)
                if pc == symbols["syntrel_entry_stack"]:
                    if count is not None:
                        raise RuntimeError(f"Missing return from {function}")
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
