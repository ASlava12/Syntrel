"""Cross-build the file tests, then run them on Windows or with Wine."""
from pathlib import Path
import subprocess
import sys
import tempfile


def build(cli, target, root):
    root.mkdir(parents=True, exist_ok=True)
    fixtures = Path(__file__).parent / "fixtures"
    copy = fixtures.parents[2] / "examples/working/file_copy.lsyn"
    arch = {"windows-386": "x86", "windows-x64": "x86_64", "windows-arm64": "aarch64"}[target]
    subprocess.run(["zig", "cc", "-target", arch + "-windows-gnu", "-Os", "-municode",
                    fixtures.parent / "windows_pipe.c", "-o", root / "pipe.exe"], check=True)
    for name in ("portable_files", "stream_scope", "stdin_scope", "file_limits", "files", "budget"):
        source = copy if name in ("files", "budget") else fixtures / (name + ".lsyn")
        flags = ["--file-io-bytes", "7"] if name == "budget" else []
        subprocess.run([cli, "build", "--target", target, *flags, source, root / (name + ".exe")], check=True)


def run(root, runner, work):
    def execute(name, *args, error=None, data=None, allow_sharing=False):
        with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
            p = subprocess.run([*runner, root / (name + ".exe"), *args], input=data, cwd=work,
                               stdout=out, stderr=err, timeout=90)
            out.seek(0)
            err.seek(0)
            stdout, stderr = out.read(), err.read()
        if allow_sharing and p.returncode == 1 and b"FileError.PermissionDenied" in stderr:
            print("Open reader prevented replacement, checking original data")
            return False
        assert p.returncode == int(error is not None) and not stdout, (p, stdout, stderr)
        assert (error in stderr if error else not stderr), (p, stderr)
        return True

    src = work / "данные 🌳"
    dst = work / "copy with spaces"
    src.write_bytes(bytes(range(256)) * 300)
    execute("files", src.name, dst.name)
    assert src.read_bytes() == dst.read_bytes()
    src.write_text("Привет🌳", encoding="utf-8")
    execute("files", src.name, dst.name, "--text", "--sync-data")
    saved = dst.read_bytes()
    assert saved == src.read_bytes()
    for path, code in [("NUL.txt", "InvalidPath"), ("a:stream:bad", "InvalidPath"),
                       ("missing", "NotFound"), (".", "NotRegular")]:
        execute("files", path, dst.name, error=("FileError." + code).encode())
        assert dst.read_bytes() == saved
    src.write_bytes(b"bad\xff")
    execute("files", src.name, dst.name, "--text", error=b"FileError.InvalidUtf8")
    assert dst.read_bytes() == saved
    execute("budget", src.name, dst.name, error=b"error[E_LIMIT]")
    assert dst.read_bytes() == saved
    execute("files", src.name, "NUL", error=b"FileError.InvalidPath")
    execute("files", src.name, ".", error=b"FileError.NotRegular")
    src.write_bytes(b"abcd")
    replaced = execute("stream_scope", src.name, "missing", allow_sharing=True)
    assert src.read_bytes() == (b"zzzz" if replaced else b"abcd")
    execute("portable_files", src.name)
    assert src.read_bytes() == "a🌳\r\nline\n".encode()
    src.write_bytes("💡".encode())
    execute("file_limits", src.name, "tasks")
    dst.write_bytes(b"ab\xff\0c")
    (work / "empty").touch()
    execute("file_limits", src.name, dst.name, "empty")
    execute("stdin_scope", data="a🌳".encode())
    subprocess.run([*runner, root / "pipe.exe", "portable_files.exe"], cwd=root, check=True, timeout=90)
    assert not list(work.glob(".syntrel-*"))
    print("Windows file I/O, Unicode, limits, tasks, readers and stdin OK")


if __name__ == "__main__":
    if len(sys.argv) == 5 and sys.argv[1] == "build":
        build(sys.argv[2], sys.argv[3], Path(sys.argv[4]).resolve())
    elif len(sys.argv) >= 3 and sys.argv[1] == "run":
        with tempfile.TemporaryDirectory() as tmp:
            run(Path(sys.argv[2]).resolve(), sys.argv[3:], Path(tmp))
    else:
        sys.exit("windows_files.py build <syntrel> <windows-ARCH> <dir> | run <dir> [wine]")
