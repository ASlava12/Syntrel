"""Build RV64 user executables and a kernel with 2–8 slots and an optional queue."""
import argparse
from pathlib import Path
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
    "tasks": ("schedule", "report_slots", "completion", "console"),
    "memory": ("descriptors", "write_source"),
    "loader": ("validate", "dispatch"),
    "trap": ("fault",),
}


def embed(out, results=False):
    assemble(out, "elf")
    objects = [fn + ".o" for group in KERNEL.values() for fn in group]
    if results:
        objects.append("process_row.o")
    link(out, "virt.ld", ["elf.o", *objects], "kernel.elf")


def queue_images(out, count, results=False, slots=2):
    if not 2 <= slots <= 8:
        raise ValueError("expected 2 to 8 slots")
    # Only generated basenames appear in assembler source.
    with (out / "queue.inc").open("w") as stream:
        stream.write(f".equ SLOT_COUNT, {slots}\n.equ IMAGE_COUNT, {count + 2}\n.equ PRINT_RESULTS, {int(results)}\n")
        for i in range(count):
            stream.write(f'.balign 8\nqueued_{i}:\n.incbin "queued_{i}.elf"\nqueued_end_{i}:\n')
        stream.write('.balign 8\nqueue_entries:\n.quad first_image, first_end\n.quad second_image, second_end\n')
        for i in range(count):
            stream.write(f'.quad queued_{i}, queued_end_{i}\n')


def build(out, first, second, cli, pending=(), results=False, slots=2):
    out.mkdir(parents=True, exist_ok=True)

    def emit(source, fn, obj):
        subprocess.run([cli, "emit-object", source, fn, out / obj, "riscv64-virt",
                        "--stack-guard", "--export", fn], check=True)

    assemble(out, "user")
    programs = [("first", first), ("second", second)]
    programs.extend((f"queued_{i}", path) for i, path in enumerate(pending))
    for slot, program in programs:
        emit(program, "program", slot + ".o")
        link(out, "user.ld", ["user.o", slot + ".o"], slot + ".elf")
    queue_images(out, len(pending), results, slots)
    if results:
        emit(SRC / "tasks.lsyn", "process_row", "process_row.o")
    for source, functions in KERNEL.items():
        for fn in functions:
            emit(SRC / (source + ".lsyn"), fn, fn + ".o")
    embed(out, results)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--first", type=Path, default=SRC / "sum.lsyn")
    parser.add_argument("--second", type=Path, default=SRC / "squares.lsyn")
    parser.add_argument("--next", action="append", type=Path, default=[], dest="pending",
                        help="run this program in the next free slot (repeatable, FIFO)")
    parser.add_argument("--slots", type=int, choices=range(2, 9), default=2,
                        help="maximum number of runnable programs (default: 2)")
    parser.add_argument("--results", action="store_true", help="print one record per image after the summary")
    parser.add_argument("--cli", default="syntrel")
    args = parser.parse_args()
    build(args.out, args.first, args.second, args.cli, args.pending, args.results, args.slots)
