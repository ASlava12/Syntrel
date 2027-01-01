"""Link and run the audited task probe on Windows, or with Zig and Wine."""
import io
from pathlib import Path
import struct
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parent
MACHINES = {"arm64": 0xaa64, "x64": 0x8664, "386": 0x14c}
PROBES = ("blob_runtime", "task_memory", "check_task_borrow")


def check_machine(path, arch, *, executable=False):
    data = path.read_bytes()
    offset = 0
    if executable:
        if len(data) < 64 or data[:2] != b"MZ":
            raise ValueError(f"{path}: missing DOS header")
        offset = int.from_bytes(data[60:64], "little")
        if offset < 64 or data[offset:offset+4] != b"PE\0\0" or len(data) < offset+94:
            raise ValueError(f"{path}: missing PE header")
        magic = 0x10b if arch == "386" else 0x20b
        if struct.unpack_from("<H", data, offset+24)[0] != magic or data[offset+92:offset+94] != b"\x03\0":
            raise ValueError(f"{path}: expected a Windows console application")
        offset += 4
    if len(data) < offset+20 or int.from_bytes(data[offset:offset+2], "little") != MACHINES[arch]:
        raise ValueError(f"{path}: wrong COFF machine for {arch}")


def native(obj, arch, work):
    check_machine(obj, arch)
    config = ["cmake", "-S", ROOT / "portable", "-B", work, "-A", {"x64": "x64", "arm64": "ARM64"}[arch],
              "-DSYNTREL_MEMORY_TESTS=ON", "-DSYNTREL_REQUIRE_MSVC=ON", f"-DSYNTREL_TASK_OBJECT={obj}"]
    subprocess.run(config, check=True, timeout=120)
    subprocess.run(["cmake", "--build", work, "--config", "Release", "--parallel", "3"], check=True, timeout=300)
    markers = bytearray()
    for name in PROBES:
        exe = work / "Release" / (name + ".exe")
        check_machine(exe, arch, executable=True)
        result = subprocess.run([exe], timeout=120)
        if result.returncode:
            return subprocess.CompletedProcess(result.args, result.returncode, bytes(markers))
        label = "task_borrow:trial" if name == "check_task_borrow" else name
        markers.extend(f"{label} passed\n".encode())
    return subprocess.CompletedProcess(config, 0, bytes(markers))


def zig_build(obj, arch, work):
    check_machine(obj, arch)
    cpu = {"arm64": "aarch64", "x64": "x86_64", "386": "x86"}[arch]
    flags = ["-Os", "-target", cpu + "-windows-gnu", "-I", ROOT / "include"]
    cxx = ["zig", "c++", *flags, "-std=c++20"]
    driver = work / "main.obj"
    subprocess.run(["zig", "cc", *flags, "-c", ROOT / "portable/check_task_borrow.c", "-o", driver],
                   check=True, timeout=90)
    units = []
    for unit in ("blob", "bigint", "list", "list_wire", "tasks"):
        units.append(work / (unit + ".obj"))
        subprocess.run([*cxx, "-c", ROOT / f"runtime/{unit}.cpp", "-o", units[-1]], check=True, timeout=120)
    for name in PROBES:
        exe = work / (name + ".exe")
        inputs = [driver, obj] if name == "check_task_borrow" else [ROOT / f"tests/{name}_tests.cpp"]
        inputs.extend(units[:1] if name == "blob_runtime" else units)
        subprocess.run([*cxx, "-static", *inputs, "-o", exe], check=True, timeout=300)
        check_machine(exe, arch, executable=True)


def wine(obj, arch, image, work):
    zig_build(obj, arch, work)
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w") as archive:
        for name in PROBES:
            archive.add(work / (name + ".exe"), arcname=name + ".exe")
    cpu, machine = ("arm64", "aarch64") if arch == "arm64" else ("amd64", "x86_64")
    script = """cd /tmp
test "$(uname -m)" = "$1"
mkdir -m 700 "$HOME"
tar xf -
/usr/lib/wine/wine64 --version
/usr/lib/wine/wine64 blob_runtime.exe
echo 'blob_runtime passed'
/usr/lib/wine/wine64 task_memory.exe
echo 'task_memory passed'
/usr/lib/wine/wine64 check_task_borrow.exe
echo 'task_borrow:trial passed'
"""
    command = ["docker", "run", "--rm", "--pull=never", "--platform=linux/" + cpu,
               "--network=none", "--read-only", "--tmpfs", "/tmp:exec,size=1g",
               "--env", "HOME=/tmp/user", "--env", "WINEPREFIX=/tmp/user/prefix", "--env", "WINEDEBUG=-all",
               "--entrypoint", "/bin/sh", "-i", image, "-ec", script, "wine-test", machine]
    return subprocess.run(command, input=data.getvalue(), stdout=subprocess.PIPE, timeout=300)
