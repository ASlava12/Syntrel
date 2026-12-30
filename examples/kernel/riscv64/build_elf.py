"""Build RV64 user executables and a kernel with 2–8 slots and an optional queue."""
import argparse
from pathlib import Path
import re
import subprocess

SRC = Path(__file__).resolve().parent


def assemble(out, name):
    subprocess.run(["llvm-mc", "-I", SRC, "-triple=riscv64-unknown-none-elf",
                    "-mattr=+m,+a,+c,+zicsr,+zifencei", "-filetype=obj",
                    SRC / (name + ".S"), "-o", name + ".o"], cwd=out, check=True)


def link(out, script, objects, dest):
    subprocess.run(["ld.lld", "-m", "elf64lriscv", "--no-relax", "--no-undefined",
                    "-static", "-T", SRC / script, *objects, "-o", dest], cwd=out, check=True)


KERNEL = {
    "tasks": ("schedule", "report_slots", "completion", "console", "console_input"),
    "memory": ("descriptors", "write_source"),
    "loader": ("validate", "dispatch"),
    "trap": ("fault",),
}


SMP_KERNEL = {
    "tickets": ("take_ticket", "wait_turn", "pass_turn"),
    "ipi": ("publish_job", "receive_job"),
    "tasks": ("parallel_console", "completion", "console_input"),
    "memory": KERNEL["memory"],
    "loader": KERNEL["loader"],
}


def embed(out, results=False, smp=False):
    start = "smp" if smp else "elf"
    assemble(out, start)
    groups = SMP_KERNEL if smp else KERNEL
    objects = [fn + ".o" for group in groups.values() for fn in group]
    if smp:
        objects.append("tick.o")
    if results or smp:
        objects.append("process_row.o")
    link(out, "virt.ld", [start + ".o", *objects], "kernel.elf")


def validate_reader(reader, images):
    if reader is not None and (type(reader) is not int or not 1 <= reader <= images):
        raise ValueError(f"--stdin expects a PID from 1 to {images} or 'none'")


def queue_images(out, count, results=False, slots=2, *, reader=1):
    validate_reader(reader, count + 2)
    if not 2 <= slots <= 8:
        raise ValueError("expected 2 to 8 slots")
    # Only generated basenames appear in assembler source.
    with (out / "queue.inc").open("w") as stream:
        stream.write(f".equ SLOT_COUNT, {slots}\n.equ IMAGE_COUNT, {count + 2}\n.equ PRINT_RESULTS, {int(results)}\n")
        stream.write(f".equ STDIN_PID, {reader or 0}\n")
        for i in range(count):
            stream.write(f'.balign 8\nqueued_{i}:\n.incbin "queued_{i}.elf"\nqueued_end_{i}:\n')
        stream.write('.balign 8\nqueue_entries:\n.quad first_image, first_end\n.quad second_image, second_end\n')
        for i in range(count):
            stream.write(f'.quad queued_{i}, queued_end_{i}\n')


def verify_loader_budget(report, assembly):
    # Both single-hart and SMP kernels use the same call site in elf.S.
    assembly = "\n".join(line.partition("#")[0] for line in assembly.splitlines())
    call = r"^[ \t]*call[ \t]+syntrel_entry_stack_as_validate[ \t]*$"
    setup = (r"^[ \t]*li a4, (\d+)\s+li a5, (\d+)\s+addi a6, sp, 1016\s+"
             r"la a7, stack_bottom\s*\n" + call)
    limits = re.findall(setup, assembly, re.MULTILINE)
    if len(limits) != 1 or len(re.findall(call, assembly, re.MULTILINE)) != 1:
        raise ValueError("Review loader.validate ABI and kernel limits in elf.S")
    match = re.fullmatch(r"steps\t(\d+)\ncall_depth\t(\d+)\n", report)
    if not match:
        raise ValueError("Expected a finite step-bound report for loader.validate")
    steps, depth = map(int, match.groups())
    budget, levels = map(int, limits[0])
    if not 0 < steps <= budget or not 0 < depth <= levels:
        raise ValueError(f"loader.validate exceeds kernel limits ({steps}/{budget} steps, "
                         f"{depth}/{levels} call depth)")
    return steps, depth, budget, levels


def loader_budget(cli):
    report = subprocess.check_output([cli, "step-bound", SRC / "loader.lsyn", "validate"],
                                     text=True, timeout=20)
    return verify_loader_budget(report, (SRC / "elf.S").read_text())


def build(out, first, second, cli, pending=(), results=False, slots=2, smp=False, *, reader=1):
    validate_reader(reader, len(pending) + 2)
    loader_budget(cli)
    out.mkdir(parents=True, exist_ok=True)

    def emit(source, fn, obj, export=None):
        subprocess.run([cli, "emit-object", source, fn, out / obj, "riscv64-virt",
                        "--stack-guard", "--export", export or fn], check=True)

    assemble(out, "user")
    programs = [("first", first), ("second", second)]
    programs.extend((f"queued_{i}", path) for i, path in enumerate(pending))
    for slot, program in programs:
        emit(program, "program", slot + ".o")
        link(out, "user.ld", ["user.o", slot + ".o"], slot + ".elf")
    results = results or smp
    queue_images(out, len(pending), results, slots, reader=reader)
    if smp:
        emit(SRC / "timer.lsyn", "watchdog", "tick.o", "tick")
    if results:
        emit(SRC / "tasks.lsyn", "parallel_row" if smp else "process_row", "process_row.o", "process_row")
    groups = SMP_KERNEL if smp else KERNEL
    for source, functions in groups.items():
        for fn in functions:
            emit(SRC / (source + ".lsyn"), fn, fn + ".o")
    embed(out, results, smp)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--first", type=Path, default=SRC / "sum.lsyn")
    parser.add_argument("--second", type=Path, default=SRC / "squares.lsyn")
    parser.add_argument("--next", action="append", type=Path, default=[], dest="pending",
                        help="run this program in the next free slot (repeatable, FIFO)")
    parser.add_argument("--slots", type=int, choices=range(2, 9), default=2,
                        help="maximum number of runnable programs (default: 2)")
    parser.add_argument("--smp", action="store_true",
                        help="refill free harts from the ELF queue (QEMU -smp must match --slots, implies --results)")
    parser.add_argument("--results", action="store_true", help="print one record per image after the summary")
    parser.add_argument("--stdin", action="append", metavar="PID|none",
                        help="console reader by submission PID, or none to disable input (default: 1)")
    parser.add_argument("--cli", default="syntrel")
    args = parser.parse_args()
    if args.stdin and len(args.stdin) != 1:
        parser.error("--stdin accepts only one reader")
    value = args.stdin[0] if args.stdin else "1"
    if value != "none" and not (value.isascii() and value.isdecimal()):
        parser.error("--stdin expects a decimal PID or 'none'")
    try:
        reader = None if value == "none" else int(value)
        validate_reader(reader, len(args.pending) + 2)
        build(args.out, args.first, args.second, args.cli, args.pending, args.results,
              args.slots, args.smp, reader=reader)
    except ValueError as error:
        parser.error(str(error))
