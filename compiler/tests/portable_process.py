"""Run Linux and Android console probes directly or through a QEMU user-mode runner."""
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile


def exercise(command, tutorial=False):
    server = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        assert select.select([server.stdout], [], [], 20)[0], command
        line = server.stdout.readline()
        if not line:
            raise AssertionError((command, server.communicate(timeout=5)))
        port = int(line.removeprefix(b"127.0.0.1:") if tutorial else line)
        assert 0 < port <= 65535
        samples = ["Привет!\n".encode()] if tutorial else [bytes(range(256)) * 300, b""]
        for data in samples:
            with socket.create_connection(("127.0.0.1", port), timeout=10) as client:
                client.sendall(data)
                client.shutdown(socket.SHUT_WR)
                reply = bytearray()
                while chunk := client.recv(4096):
                    reply.extend(chunk)
                assert reply == (data if tutorial else data + b"done"), (command, len(reply))
        out, err = server.communicate(timeout=10)
        assert (server.returncode, out, err) == (0, b"", b""), (command, out, err)
    finally:
        if server.poll() is None:
            server.kill()
        server.wait()


def files(command):
    def run(status, *args):
        p = subprocess.run([*command, *args], cwd=root, capture_output=True, timeout=20)
        assert p.returncode == status and not p.stdout, p
        if status != 1:
            assert not p.stderr, p
        return p.stderr

    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        src, dst = root / "данные.bin", root / "copy with spaces"
        run(2)
        src.write_bytes(bytes(range(256)) * 300)
        run(0, src, dst)
        assert dst.read_bytes() == src.read_bytes()
        src.write_text("Привет!\n", encoding="utf-8")
        with dst.open("rb") as old:
            run(0, src, dst, "--text", "--sync-data")
            assert old.read() == bytes(range(256)) * 300
        saved = src.read_bytes()
        assert dst.read_bytes() == saved
        src.write_bytes(b"bad\xff")
        assert b"FileError.InvalidUtf8" in run(1, src, dst, "--text")
        assert b"FileError.NotFound" in run(1, root / "missing", dst)
        assert dst.read_bytes() == saved


if __name__ == "__main__":
    root = Path(sys.argv[1]).resolve()
    prefix = sys.argv[2:]
    exercise([*prefix, root / "server"])
    files([*prefix, root / "files"])
    with tempfile.TemporaryDirectory() as work:
        # Identical low 32 bits distinguish a real large offset from truncation.
        sparse = Path(work) / "sparse"
        with sparse.open("wb") as f:
            f.seek(3)
            f.write(b"head")
            f.seek(2**32 + 3)
            f.write(b"tail")
        subprocess.run([*prefix, root / "portable_offset", sparse], check=True, timeout=20)
        path = Path(work) / "stream"
        path.write_bytes(b"abcd")
        for exe, args in [("stream_scope", [path, "missing"]), ("tcp_tasks", [])]:
            p = subprocess.run([*prefix, root / exe, *args], cwd=work, capture_output=True, timeout=40)
            assert (p.returncode, p.stdout, p.stderr) == (0, b"", b""), p
        assert path.read_bytes() == b"zzzz"
        p = subprocess.run([*prefix, root / "limited", path, "out"], cwd=work, capture_output=True, timeout=10)
        assert p.returncode == 1 and b"E_LIMIT" in p.stderr and b"file_copy.lsyn:" in p.stderr, p
        assert not (Path(work) / "out").exists()
    print("loopback TCP, file replacement, tasks, limits and diagnostics OK")
