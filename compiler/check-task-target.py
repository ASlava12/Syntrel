"""Run task memory and packed ABI tests against a freshly audited object."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parent

# Syntrel target suffix -> GNU cross prefix and QEMU user-mode executable.
QEMU = {
    "386": ("i686-linux-gnu", "qemu-i386"),
    "arm": ("arm-linux-gnueabihf", "qemu-arm"),
    "loong64": ("loongarch64-linux-gnu", "qemu-loongarch64"),
    "mips64": ("mips64-linux-gnuabi64", "qemu-mips64"),
    "mips64le": ("mips64el-linux-gnuabi64", "qemu-mips64el"),
    "ppc64le": ("powerpc64le-linux-gnu", "qemu-ppc64le"),
    "riscv64": ("riscv64-linux-gnu", "qemu-riscv64"),
    "s390x": ("s390x-linux-gnu", "qemu-s390x"),
    "x64": ("x86_64-linux-gnu", "qemu-x86_64"),
}


# Match Syntrel's O32 soft-float and big-endian ELFv2 profiles with musl.
ZIG_QEMU = {
    "mips": ("mips-linux-musleabi", "qemu-mips"),
    "mipsle": ("mipsel-linux-musleabi", "qemu-mipsel"),
    "ppc64": ("powerpc64-linux-musl", "qemu-ppc64"),
}


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def container_input(obj):
    # No workspace mount. Send just the driver, runtime sources and object.
    files = [ROOT / "run-task-check.sh", ROOT / "portable/check_task_borrow.c",
             ROOT / "tests/task_memory_tests.cpp", ROOT / "tests/blob_runtime_tests.cpp", ROOT / "include"]
    files.extend((ROOT / "runtime").glob("*.hpp"))
    files.extend(ROOT / "runtime" / (unit + ".cpp") for unit in ("bigint", "blob", "list", "list_wire", "tasks"))
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w") as archive:
        for path in files:
            archive.add(path, arcname=str(path.relative_to(ROOT)))
        archive.add(obj, arcname="trial.o")
    return data.getvalue()


def execute(obj, arch, image):
    env = os.environ.copy()
    data = None
    emulator = []
    compilers = {}
    script = ["sh", ROOT / "run-task-check.sh", obj]
    if arch in ZIG_QEMU:
        triple, binary = ZIG_QEMU[arch]
        emulator.append(binary)
        script.extend(["--zig", triple])
    elif arch:
        prefix, binary = QEMU[arch]
        emulator.append(binary)
        compilers = {"CC": prefix + "-gcc", "CXX": prefix + "-g++"}
    if image:
        if arch in ZIG_QEMU:
            # Zig runs on the build host. Only the emulator is needed in the image.
            data = subprocess.check_output([*script, "--archive"], timeout=300)
            argument = "--run-prebuilt"
        else:
            data = container_input(obj)
            argument = "trial.o"
        command = ["docker", "run", "--rm", "--pull=never", "--platform=linux/arm64",
                   "--network=none", "--read-only", "--tmpfs", "/tmp:exec,size=384m"]
        for key, value in compilers.items():
            command.extend(["--env", f"{key}={value}"])
        command.extend(["--entrypoint", "/bin/sh", "-i", image, "-ec",
                        'cd /tmp; test "$(uname -m)" = aarch64; tar xf -; sh run-task-check.sh "$@"',
                        "task-check", argument, *emulator])
    else:
        env.update(compilers)
        command = [*script, *emulator]
    return subprocess.run(command, env=env, input=data, stdout=subprocess.PIPE, timeout=300)


def record(row, result):
    lines = result.stdout.splitlines()
    memory = b"task_memory passed" in lines
    row["runtime"] = "passed" if memory else "unconfirmed"
    row["aot"] = "passed" if memory and b"task_borrow:trial passed" in lines and not result.returncode else "unconfirmed"
    row["blob_runtime"] = "passed" if b"blob_runtime passed" in lines else "unconfirmed"
    if row["aot"] != "passed" or row["blob_runtime"] != "passed":
        raise RuntimeError(f"task checks incomplete (exit {result.returncode}): {lines!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--qemu", choices=sorted({**QEMU, **ZIG_QEMU}),
                       help="use QEMU with Zig on the host for mips, mipsle and ppc64, GNU cross tools otherwise")
    group.add_argument("--qemu-arm", dest="qemu", action="store_const", const="arm", help="alias for --qemu arm")
    parser.add_argument("--linux-arm64-image", help="run tools in an existing local Linux ARM64 Docker image")
    group.add_argument("--wine", choices=("arm64", "x64"), help="test a Windows GNU object using Zig and Wine")
    parser.add_argument("--wine-image", help="local Debian image with /usr/lib/wine/wine64")
    group.add_argument("--windows-native", action="store_true", help="link an audited trial.obj on Windows with MSVC")
    args = parser.parse_args()
    if bool(args.wine) != bool(args.wine_image):
        parser.error("--wine and --wine-image must be used together")
    if args.linux_arm64_image and (args.wine or args.windows_native):
        parser.error("--linux-arm64-image is only for Linux targets")
    if args.windows_native:
        arch = {"amd64": "x64", "arm64": "arm64"}.get(platform.machine().lower())
        if platform.system() != "Windows" or not arch:
            parser.error("native MSVC tests require a Windows x64 or ARM64 host")
        target, runner = "windows-" + arch, "windows/msvc"
    elif args.wine:
        arch = args.wine
        target, runner = "windows-" + arch + "-gnu", "container/wine64"
    elif args.qemu:
        profiles = ZIG_QEMU if args.qemu in ZIG_QEMU else QEMU
        target, runner = "linux-" + args.qemu, profiles[args.qemu][1]
        if args.linux_arm64_image:
            runner = "container/" + runner
    elif args.linux_arm64_image:
        target, runner = "linux-arm64", "container"
    else:
        system = {"Darwin": "macos", "Linux": "linux"}.get(platform.system())
        arch = {"aarch64": "arm64", "arm64": "arm64", "x86_64": "x64"}.get(platform.machine())
        if not system or not arch:
            parser.error("no native task test profile for this host")
        target, runner = f"{system}-{arch}", "native"

    build = args.build.resolve()
    path = build / "safety-matrix.json"
    matrix = json.loads(path.read_text())
    cli = build / "compiler/syntrel"
    if matrix["revision"] != os.getenv("GITHUB_SHA") or (
            not args.windows_native and matrix["cli_sha256"] != digest(cli)):
        parser.error("compiler or revision changed, regenerate the safety matrix")
    row = matrix["targets"][target]
    if args.wine or args.windows_native:
        cpu = {"arm64": "aarch64", "x64": "x86_64"}[arch]
        triple = cpu + ("-w64-windows-gnu" if args.wine else "-pc-windows-msvc")
        if row["triple"] != triple:
            parser.error(f"{target}: expected {triple} in safety matrix")
    if row["object"] != "emitted":
        parser.error(f"{target}: missing audited object")
    row.update(blob_runtime="not_run", runtime="not_run", aot="not_run", runner=runner, sanitized=False)
    path.write_text(json.dumps(matrix, indent=2) + "\n")
    with tempfile.TemporaryDirectory(dir=build) as temp:
        if args.windows_native:
            obj = build / "trial.obj"
        else:
            obj = Path(temp) / "trial.o"
            subprocess.run([cli, "emit-object", ROOT / "tests/fixtures/task_borrow.lsyn", "trial", obj,
                            target, "--report"], check=True, stdout=subprocess.PIPE, timeout=60)
        if digest(obj) != row["object_sha256"]:
            parser.error("object changed, regenerate the safety matrix")
        if args.wine or args.windows_native:
            import windows_memory
            if args.wine:
                result = windows_memory.wine(obj, args.wine, args.wine_image, Path(temp))
            else:
                result = windows_memory.native(obj, arch, Path(temp))
        else:
            result = execute(obj, args.qemu, args.linux_arm64_image)
        try:
            record(row, result)
        finally:
            path.write_text(json.dumps(matrix, indent=2) + "\n")
        print(f"{target} ({runner}): blob_runtime, task_memory and task_borrow:trial passed")


if __name__ == "__main__":
    main()
