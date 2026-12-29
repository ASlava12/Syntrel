"""Build on a Zig host, then run on Windows or through Wine on the matching CPU."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def build(cli, target, root):
    machine = {"windows-x64": 0x8664, "windows-arm64": 0xaa64, "windows-386": 0x14c}[target]
    root.mkdir(parents=True, exist_ok=True)
    tests = Path(__file__).resolve().parent
    tasks = tests / "fixtures/portable_tasks.lsyn"
    (root / "portable_float.py").write_bytes((tests / "portable_float.py").read_bytes())
    loop = root / "loop.lsyn"
    loop.write_text("@entry\nfunction main() -> ExitStatus:\n    while true:\n        pass\n    return ExitStatus(0)\n")
    for name, source, flags in [
        ("join", tests.parents[1] / "examples/working/join_args.lsyn", []),
        ("float", tests / "fixtures/portable_float.lsyn", []),
        ("tasks", tasks, ["--wall-ms", "10000", "--trace"]),
        ("limit", tasks, ["--steps", "1", "--trace"]),
        ("loop", loop, ["--wall-ms", "20"]),
    ]:
        exe = root / (name + ".exe")
        subprocess.run([cli, "build", "--target", target, *flags, source, exe], check=True)
        data = exe.read_bytes()
        assert data[:2] == b"MZ"
        off, = struct.unpack_from("<I", data, 60)
        assert data[off:off+4] == b"PE\0\0"
        assert struct.unpack_from("<H", data, off + 4)[0] == machine
        assert struct.unpack_from("<H", data, off + 24)[0] == (0x10b if machine == 0x14c else 0x20b)
        assert struct.unpack_from("<H", data, off + 24 + 68)[0] == 3  # console
    # Exercise the packed C ABI separately from the standalone launcher.
    arch = target.split("-")[1]
    triple = {"386": "x86", "x64": "x86_64", "arm64": "aarch64"}[arch] + "-windows-gnu"
    profile = target if arch == "386" else target + "-gnu"
    compiler = tests.parent
    probe = compiler.parent / "examples/edge/http/websocket/portable.lsyn"
    with tempfile.TemporaryDirectory() as work:
        obj, driver = Path(work) / "frame.obj", Path(work) / "driver.obj"
        subprocess.run([cli, "emit-object", probe, "inspect", obj, profile], check=True)
        flags = ["-Os", "-target", triple, "-I", compiler / "include"]
        subprocess.run(["zig", "cc", *flags, "-c", compiler / "portable/check_frame.c", "-o", driver], check=True)
        units = [compiler / f"runtime/{unit}.cpp" for unit in ("bigint", "blob", "list", "list_wire")]
        subprocess.run(["zig", "c++", *flags, "-std=c++20", "-static", *units,
                        driver, obj, "-o", root / "frame.exe"], check=True)
    print(target, "PE headers OK")


def run(root, runner):
    def check(name, *args, status=0, out="", error=b""):
        # A newly started Wine service can inherit pipes and keep them open
        # after the actual command exits. Read files after waiting on the child.
        with tempfile.TemporaryFile() as stdout, tempfile.TemporaryFile() as stderr:
            p = subprocess.run([*runner, root / (name + ".exe"), *args],
                               stdout=stdout, stderr=stderr, timeout=120)
            stdout.seek(0)
            stderr.seek(0)
            p.stdout, p.stderr = stdout.read(), stderr.read()
        assert (p.returncode, p.stdout) == (status, out.encode()), p
        if error:
            assert b"error[E_LIMIT]" in p.stderr and error in p.stderr, p
        else:
            assert not p.stderr, p
        return p.stderr

    check("join", status=2, out="Usage: join_args SEPARATOR ITEM...\n")
    words = ["Два слова", "", 'a"b', "木", "🐱", "C:\\folder with spaces\\"]
    check("join", " / ", *words, out=" / ".join(words) + "\n")
    check("tasks", "Иван", "🌿", out="Иван 12 123456789012345678901234567932\n🌿 24 123456789012345678901234567932\n")
    trace = check("tasks", "deep", "x", status=1, error=b"insufficient native stack space")
    assert b"called from" in trace and b"portable_tasks.lsyn:" in trace, trace
    check("limit", "a", "b", status=1, error=b"step budget exhausted")
    check("loop", status=124)
    check("frame", out="Edge WebSocket: Hello, truncation, invalid frame, limits OK\r\n")
    subprocess.run([sys.executable, root / "portable_float.py", *runner, root / "float.exe"], check=True)
    print("Unicode, tasks, big integers, stack, trace, steps, deadline and Edge WebSocket OK")


if __name__ == "__main__":
    if len(sys.argv) == 5 and sys.argv[1] == "build":
        build(sys.argv[2], sys.argv[3], Path(sys.argv[4]).resolve())
    elif len(sys.argv) >= 3 and sys.argv[1] == "run":
        run(Path(sys.argv[2]).resolve(), sys.argv[3:])
    else:
        sys.exit("windows_process.py build <syntrel> <windows-ARCH> <dir> | run <dir> [wine]")
