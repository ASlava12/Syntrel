"""Loopback HTTP/2 prior-knowledge test. Only Python's standard library is needed."""
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve().parents[2] / "examples/edge/http/http2/local.lsyn"
magic = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"


def frame(kind, flags=0, stream=0, body=b""):
    return len(body).to_bytes(3, "big") + struct.pack("!BBI", kind, flags, stream) + body


def take(sock, size):
    data = b""
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        assert chunk, (size, data)
        data += chunk
    return data


def receive(sock):
    header = take(sock, 9)
    return (*struct.unpack("!BBI", header[3:]), take(sock, int.from_bytes(header[:3], "big")))


def preface(sock, options=b""):
    sock.sendall(magic[:7])
    sock.sendall(magic[7:])
    assert receive(sock) == (4, 0, 0, struct.pack("!HI", 3, 64))
    sock.sendall(frame(4, body=options))
    assert receive(sock) == (4, 1, 0, b"")
    sock.sendall(frame(4, 1))


def fatal(addr, data, code):
    with socket.create_connection(addr, timeout=5) as sock:
        sock.sendall(magic + data)
        assert receive(sock)[:3] == (4, 0, 0)
        if data.startswith(frame(4)):
            assert receive(sock) == (4, 1, 0, b"")
        assert receive(sock) == (7, 0, 0, struct.pack("!II", 1 if code == 9 else 0, code))
        assert sock.recv(1) == b""


def post(stream, length=None, flags=4):
    block = b"\x83\x86\x84\x01\x01a"
    if length is not None:
        block += b"\x0f\x0d" + bytes([len(length)]) + length
    return frame(1, flags, stream, block)


def uploads(addr):
    chunk = b"x" * 16384
    update = struct.pack("!I", 32768)
    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock)
        sock.sendall(post(1, b"65537") + post(3) + frame(0, 0, 1, chunk) +
                     frame(0, 0, 3, chunk))
        assert receive(sock) == (8, 0, 0, update)
        sock.sendall(frame(0, 8, 1, b"\x02" + chunk[3:] + bytes(2)))
        assert receive(sock) == (8, 0, 1, update)
        sock.sendall(frame(1, 5, 3, b"\x00\x01x\x01y"))
        assert receive(sock)[:3] == (1, 4, 3)
        assert receive(sock) == (0, 1, 3, b"16384\n")
        sock.sendall(frame(0, 0, 1, chunk))
        assert receive(sock) == (8, 0, 0, update)
        sock.sendall(frame(0, 0, 1, chunk))
        assert receive(sock) == (8, 0, 1, update)
        sock.sendall(frame(0, 1, 1, b"last"))
        assert receive(sock)[:3] == (1, 4, 1)
        assert receive(sock) == (0, 1, 1, b"65537\n")
    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock)
        for sid, invalid in [
            (1, post(1, b"1", 5)), (3, post(3, b"18446744073709551616")),
            (5, post(5, b"-1")), (7, post(7, b"1") + frame(0, 0, 7, b"xx")),
            (9, post(9) + frame(1, 5, 9, b"\x84")),
            (11, post(11, b"3") + frame(0, 1, 11, b"ab")),
        ]:
            sock.sendall(invalid)
            assert receive(sock) == (3, 0, sid, struct.pack("!I", 1))
        sock.sendall(frame(0, 0, 11, chunk) + frame(0, 0, 11, chunk))
        assert receive(sock) == (8, 0, 0, struct.pack("!I", 32772))
        sock.sendall(post(13) + frame(3, 0, 13, bytes(4)) +
                     post(15, b"0") + frame(0, 1, 15))
        assert receive(sock)[:3] == (1, 4, 15)
        assert receive(sock) == (0, 1, 15, b"0\n")
    fatal(addr, frame(4) + frame(0, 1, 1), 1)


def exercise(addr):
    uploads(addr)
    # RFC 7541 C.4.1 and C.4.2 share the dynamic authority entry.
    first = bytes.fromhex("828684418cf1e3c2e5f23a6ba0ab90f4ff")
    second = bytes.fromhex("828684be5886a8eb10649cbf")
    with socket.create_connection(addr, timeout=5) as bad:
        bad.sendall(b"bad")
        assert bad.recv(1) == b""
    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock)
        sock.sendall(frame(1, 1, 1, first[:9]) + frame(9, 4, 1, first[9:]) +
                     frame(1, 5, 3, second) + frame(6, body=b"12345678"))
        for stream in (1, 3):
            typ, flags, sid, block = receive(sock)
            assert (typ, flags, sid) == (1, 4, stream) and block.startswith(b"\x88")
            assert receive(sock) == (0, 1, stream, b"Edge\n")
        assert receive(sock) == (6, 1, 0, b"12345678")
        # A separate peer cannot reference the first connection's dynamic table.
        fatal(addr, frame(4) + frame(1, 5, 1, second), 9)
        sock.sendall(frame(255, body=b"ignored") + frame(6, body=b"abcdefgh"))
        assert receive(sock) == (6, 1, 0, b"abcdefgh")
    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock, struct.pack("!HI", 4, 0))
        sock.sendall(frame(1, 5, 1, first) + frame(6, body=b"abcdefgh"))
        assert receive(sock)[:3] == (1, 4, 1)
        assert receive(sock) == (6, 1, 0, b"abcdefgh")
        sock.sendall(frame(8, 0, 1, struct.pack("!I", 2)))
        assert receive(sock) == (0, 0, 1, b"Ed")
        sock.sendall(frame(8, 0, 1, struct.pack("!I", 3)))
        assert receive(sock) == (0, 1, 1, b"ge\n")
        sock.sendall(frame(7, body=bytes(8)))
        assert sock.recv(1) == b""
    fatal(addr, frame(4, 1), 1)
    fatal(addr, frame(6, body=bytes(8)), 1)
    fatal(addr, frame(4, body=b"x"), 6)
    fatal(addr, frame(4) + frame(1, 1, 1, first) + frame(9, 4, 3), 1)
    fatal(addr, frame(4) + frame(8, body=struct.pack("!I", 0x7fffffff)), 3)


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "server"
    subprocess.run([cli, "build", "-O2", source, app], check=True)
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        with subprocess.Popen(command, stdout=subprocess.PIPE) as server:
            try:
                host, port = server.stdout.readline().strip().split(b":")
                assert host == b"127.0.0.1"
                exercise(("127.0.0.1", int(port)))
            finally:
                server.terminate()
