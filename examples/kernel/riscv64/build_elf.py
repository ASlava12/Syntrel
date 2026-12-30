"""Build two RV64 user executables and a kernel containing both images."""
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
    "tasks": ("schedule", "report", "completion", "console"),
    "memory": ("descriptors", "write_source"),
    "loader": ("validate",),
    "stacks": ("stacks",),
    "trap": ("fault",),
}


def embed(out):
    assemble(out, "elf")
    objects = [fn + ".o" for group in KERNEL.values() for fn in group]
    link(out, "virt.ld", ["elf.o", *objects], "kernel.elf")


def build(out, first, second, cli):
    out.mkdir(parents=True, exist_ok=True)

    def emit(source, fn, obj):
        subprocess.run([cli, "emit-object", source, fn, out / obj, "riscv64-virt",
                        "--stack-guard", "--export", fn], check=True)

    assemble(out, "user")
    for slot, program in (("first", first), ("second", second)):
        emit(program, "program", slot + ".o")
        link(out, "user.ld", ["user.o", slot + ".o"], slot + ".elf")
    for source, functions in KERNEL.items():
        for fn in functions:
            emit(SRC / (source + ".lsyn"), fn, fn + ".o")
    embed(out)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--first", type=Path, default=SRC / "sum.lsyn")
    parser.add_argument("--second", type=Path, default=SRC / "squares.lsyn")
    parser.add_argument("--cli", default="syntrel")
    args = parser.parse_args()
    build(args.out, args.first, args.second, args.cli)
