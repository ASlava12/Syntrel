"""Loopback HTTP/2 prior-knowledge test. Only Python's standard library is needed."""
from pathlib import Path
import hashlib
import json
import select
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


def literal(name, value, indexed=False):
    assert 0 < len(name) < 128 and len(value) < 128
    return bytes([64 if indexed else 0, len(name)]) + name + bytes([len(value)]) + value


def validate_headers(addr):
    base = b"\x82\x86\x84"
    origin = literal(b":authority", b"Example.org")
    get = base + origin
    host = literal(b"host", b"example.org:80")
    connect = literal(b":method", b"CONNECT")
    invalid = [
        base, get + origin, get + b"\x84", base + host + origin,
        get + host + host, get + literal(b"host", b"example.org:81"),
        get + literal(b"host", b"another.org"), connect + origin,
        get + literal(b"te", b"gzip"), get + literal(b"a:b", b"v"),
        get + literal(b"bad name", b"x"), get + b"\x00\x00\x00",
        literal(b":method", b"G ET") + b"\x86\x84" + origin,
    ]
    invalid += [connect + literal(b":authority", b"[::1]"),
                base + literal(b":authority", b"[::1]") + literal(b"host", b"[::2]"),
                base + literal(b":authority", b"[::1]") + literal(b"host", b"[::1]:81")]
    invalid += [base + literal(b":authority", value)
                for value in (b"::1", b"[1::2::3]", b"[::1", b"[::1]:", b"[::1]x80",
                              b"[fe80::1%25eth0]", b"[::1]:65536", b"[::ffff:1.02.3.4]")]
    invalid += [base + literal(b":authority", value)
                for value in (b"", b"user@a", b":80", b"a:", b"a:65536", b"a:+1")]
    invalid += [b"\x82\x86" + literal(b":path", path) + origin
                for path in (b"*", b"relative", b"/#frag", b"/a b", b"/a%", b"/?bad=%FG", b"/x[1]")]
    invalid += [get + literal(name, b"x") for name in
                (b"connection", b"proxy-connection", b"keep-alive", b"transfer-encoding", b"upgrade")]
    invalid += [get + literal(b"x", value) for value in
                (b" a", b"a\t", b"a\nb", b"a\rb", b"a\0b", b"\x7f")]
    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock)
        stream = 1
        for block in invalid:
            sock.sendall(frame(1, 5, stream, block))
            assert receive(sock) == (3, 0, stream, struct.pack("!I", 1)), block
            stream += 2
        for name in (b"host", b"te", b"content-length", b"connection", b"X"):
            sock.sendall(post(stream) + frame(1, 5, stream, literal(name, b"x")))
            assert receive(sock) == (3, 0, stream, struct.pack("!I", 1)), name
            stream += 2
        # The HTTP error must not roll back a successful HPACK insertion.
        block = get + literal(b"x-cache", b"ok", indexed=True) + literal(b"X", b"bad")
        sock.sendall(frame(1, 5, stream, block))
        assert receive(sock) == (3, 0, stream, struct.pack("!I", 1))
        stream += 2
        v6 = base + literal(b":authority", b"[2001:0db8::1]") + literal(b"host", b"[2001:DB8:0:0:0:0:0:1]:80")
        for block in (v6, get + b"\xbe", base + host, get + host + literal(b"te", b"Trailers"),
                      get + literal(b"x_custom", b"a\tb") + literal(b"x-empty", b"")):
            sock.sendall(frame(1, 5, stream, block))
            assert receive(sock)[:3] == (1, 4, stream), block
            assert receive(sock) == (0, 1, stream, b"Edge\n")
            stream += 2
        sock.sendall(frame(1, 4, stream, connect + literal(b":authority", b"a:443")))
        assert receive(sock)[:3] == (1, 5, stream)
        assert receive(sock) == (3, 0, stream, bytes(4))
        stream += 2
        # Valid targets for methods outside this application's Allow list.
        for block in (connect + literal(b":authority", b"[::1]:443"),
                      connect + literal(b":authority", b"a:443"),
                      literal(b":method", b"OPTIONS") + b"\x86" + literal(b":path", b"*") + origin):
            sock.sendall(frame(1, 5, stream, block))
            assert receive(sock)[:3] == (1, 5, stream)
            stream += 2


def exercise(addr):
    validate_headers(addr)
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


def routed(addr):
    def get(sid, host, path=b"/", method=b"GET"):
        block = literal(b":method", method) + b"\x86" + literal(b":path", path)
        return frame(1, 5, sid, block + literal(b":authority", host))

    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock)
        alpha, beta = b"Alpha.test:80", b"beta.test"
        cases = [
            (alpha, b"/?q=1", "Hello, 雪".encode(), 200),
            (beta, b"/", b"Hello, Beta", 200),
            (alpha, b"/status", b"Hello, ready", 200),
            (beta, b"/status", b"Not found", 404),
            (b"other.test", b"/", b"Unknown site", 421),
            (alpha, b"/.well-known/acme-challenge/abc", b"abc.xyz", 200),
            (beta, b"/.well-known/acme-challenge/abc", b"Not found", 404),
        ]
        for n, (host, path, body, status) in enumerate(cases):
            sid = 2 * n + 1
            sock.sendall(get(sid, host, path))
            kind, flags, stream, block = receive(sock)
            assert (kind, flags, stream) == (1, 4, sid)
            if status in (200, 404):
                assert block[0] == {200: 0x88, 404: 0x8d}[status]
            assert receive(sock) == (0, 1, sid, body)
        sock.sendall(get(15, alpha, method=b"HEAD") + get(17, beta, method=b"POST"))
        assert receive(sock)[:3] == (1, 5, 15)
        assert receive(sock)[:3] == (1, 5, 17)
        sock.sendall(get(19, b"[2001:db8::1]:8080"))
        assert receive(sock)[:3] == (1, 4, 19)
        assert receive(sock) == (0, 1, 19, b"Hello, IPv6")
        sock.sendall(get(21, alpha, b"/a%2Fb%3Fc?keep=/?%25") + get(23, alpha, b"/a/b?c"))
        assert receive(sock)[:3] == (1, 4, 21)
        assert receive(sock) == (0, 1, 21, b"Hello, encoded")
        assert receive(sock)[:3] == (1, 4, 23)
        assert receive(sock) == (0, 1, 23, b"Not found")
    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock, struct.pack("!HI", 4, 0))
        sock.sendall(get(1, alpha) + get(3, beta))
        assert receive(sock)[:3] == (1, 4, 1)
        assert receive(sock)[:3] == (1, 4, 3)
        for sid, body in [(3, b"Hello, Beta"), (1, "Hello, 雪".encode())]:
            sock.sendall(frame(8, 0, sid, struct.pack("!I", len(body))))
            assert receive(sock) == (0, 1, sid, body)


def reload_routes(addr, server, manifest, sites):
    def publish(entries, expected):
        candidate = manifest.with_suffix(".next")
        candidate.write_text(json.dumps(entries))
        candidate.replace(manifest)
        assert select.select([server.stdout], [], [], 5)[0], "no reload notification"
        actual = server.stdout.readline().strip()
        assert actual == expected, actual

    updated = dict(host="alpha.test", owner="alice", routes=[dict(path="/", body="New")])
    old = "Hello, 雪".encode()
    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock)
        # Keep a dynamic authority reference and a partially sent body across reload.
        first = b"\x82\x86\x84" + literal(b":authority", b"alpha.test", indexed=True)
        again = b"\x82\x86\x84\xbe"
        sock.sendall(frame(1, 5, 1, first))
        assert receive(sock)[:3] == (1, 4, 1)
        assert receive(sock) == (0, 1, 1, old)
        previous = b'"' + hashlib.sha256(old).hexdigest().encode() + b'"'
        partial = again + literal(b"range", b"bytes=1-7") + literal(b"if-range", previous)
        sock.sendall(frame(4, body=struct.pack("!HI", 4, 3)) + frame(1, 5, 3, partial))
        assert receive(sock) == (4, 1, 0, b"")
        assert receive(sock)[:3] == (1, 4, 3)
        assert receive(sock) == (0, 0, 3, old[1:4])
        publish([updated, updated], b"rejected")
        publish([dict(updated, routes=[dict(path="/bad%2", body="invalid")])], b"rejected")

        def complete(sid, block, expected):
            sock.sendall(frame(1, 5, sid, block) + frame(8, 0, sid, struct.pack("!I", 256)))
            assert receive(sock)[:3] == (1, 4, sid)
            assert receive(sock) == (0, 0, sid, expected[:3])
            assert receive(sock) == (0, 1, sid, expected[3:])

        complete(5, again, old)
        # This stream has no response yet. Resolve its route only at END_STREAM.
        check = again + literal(b"if-none-match", previous)
        sock.sendall(frame(1, 4, 7, check) + frame(6, body=b"barrier!"))
        assert receive(sock) == (6, 1, 0, b"barrier!")
        publish([updated], b"reloaded")
        sock.sendall(frame(8, 0, 7, struct.pack("!I", 256)) + frame(0, 1, 7))
        assert receive(sock)[:3] == (1, 4, 7)
        assert receive(sock) == (0, 1, 7, b"Hello, New")
        complete(9, partial, b"Hello, New")
        complete(11, b"\x82\x86\x84" + literal(b":authority", b"beta.test"), b"Unknown site")
        sock.sendall(frame(8, 0, 3, struct.pack("!I", 256)))
        assert receive(sock) == (0, 1, 3, old[4:8])
        publish(sites, b"reloaded")
        complete(13, again, old)
        sock.sendall(frame(1, 5, 15, check))
        assert receive(sock)[:3] == (1, 5, 15)


def conditional(addr, work, inspect):
    body = "Hello, 雪".encode()
    tag = b'"' + hashlib.sha256(body).hexdigest().encode() + b'"'
    weak = literal(b"if-none-match", b"W/" + tag, indexed=True)
    required = literal(b"if-match", tag)
    stale = literal(b"if-match", b'"old"')
    any_tag = literal(b"if-none-match", b"*")
    proof = b"/.well-known/acme-challenge/abc"
    # The first inserted request header lives at dynamic index 62.
    cases = [
        (b"HEAD", b"/", b"", 200, tag, len(body)),
        (b"GET", b"/", literal(b"if-none-match", b'"a,b"') + weak, 304, tag, None),
        (b"HEAD", b"/", b"\xbe", 304, tag, None),
        (b"GET", b"/", literal(b"if-none-match", b'"a,b"') * 128 + b"\xbe", 304, tag, None),
        (b"HEAD", b"/", b"\xbe" * 128 + literal(b"if-none-match", b'"bad'), 200, tag, len(body)),
        (b"GET", b"/", b"\xbe" + stale, 412, None, 0),
        (b"GET", b"/", literal(b"if-match", b"W/" + tag), 412, None, 0),
        (b"GET", b"/", required + any_tag, 304, tag, None),
        (b"GET", b"/", required + literal(b"if-match", b"*"), 400, None, 0),
        (b"GET", proof, any_tag, 304, None, None),
        (b"HEAD", proof, required, 412, None, 0),
        (b"HEAD", b"/missing", any_tag, 404, None, len(b"Not found")),
        (b"GET", b"/", required, 200, tag, len(body)),
    ]
    blocks = []
    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock, struct.pack("!HI", 4, 0))
        for i, (method, path, extra, status, etag, size) in enumerate(cases):
            sid = 2*i + 1
            base = literal(b":method", method) + b"\x86" + literal(b":path", path)
            block = base + literal(b":authority", b"alpha.test") + extra
            if i == 1:
                sock.sendall(frame(1, 1, sid, block[:-3]) + frame(9, 4, sid, block[-3:]))
            else:
                sock.sendall(frame(1, 5, sid, block))
            kind, flags, stream, compressed = receive(sock)
            assert (kind, flags, stream) == (1, 4 if i == len(cases)-1 else 5, sid), sid
            file = work / f"response-{sid}"
            file.write_bytes(compressed)
            blocks.append(file)
        sock.sendall(frame(8, 0, sid, struct.pack("!I", len(body))))
        assert receive(sock) == (0, 1, sid, body)
    decoded = subprocess.check_output([inspect, *blocks]).split(b"\n\n")
    assert decoded.pop() == b"" and len(decoded) == len(cases)
    for block, (_, _, _, status, etag, size) in zip(decoded, cases):
        expected = [b":status\t" + str(status).encode()]
        if size is not None:
            expected += [b"content-type\ttext/plain", b"content-length\t" + str(size).encode()]
        if etag:
            expected.append(b"etag\t" + etag)
        assert block.splitlines() == expected, (block, expected)


def ranges(addr, work, inspect):
    body = "Hello, 雪".encode()
    tag = b'"' + hashlib.sha256(body).hexdigest().encode() + b'"'
    validator = literal(b"if-range", tag)
    one = literal(b"range", b"bytes=8-8")
    past = literal(b"range", b"bytes=99-")
    cases = [
        (b"GET", validator + one, 206, b"bytes 8-8/10", body[8:9]),
        (b"GET", literal(b"range", b"bytes=-3"), 206, b"bytes 7-9/10", body[-3:]),
        (b"GET", literal(b"range", b"bytes=2-999"), 206, b"bytes 2-9/10", body[2:]),
        (b"GET", past + validator, 416, b"bytes */10", b""),
        (b"GET", past + literal(b"if-range", b"W/" + tag), 200, None, body),
        (b"GET", one + validator * 2, 200, None, body),
        (b"GET", one * 3, 200, None, body),
        (b"GET", literal(b"range", b"bytes=0-1,4-5"), 200, None, body),
        (b"GET", past + literal(b"if-none-match", tag), 304, None, b""),
        (b"GET", one + literal(b"if-match", b'"old"'), 412, None, b""),
        (b"HEAD", past, 200, None, b""),
    ]
    blocks = []
    with socket.create_connection(addr, timeout=5) as sock:
        preface(sock, struct.pack("!HI", 4, 0))
        for index, (method, extra, status, content_range, payload) in enumerate(cases):
            sid = 2*index + 1
            base = literal(b":method", method) + b"\x86\x84" + literal(b":authority", b"alpha.test")
            sock.sendall(frame(1, 5, sid, base + extra))
            kind, flags, stream, compressed = receive(sock)
            assert (kind, flags, stream) == (1, 4 if payload else 5, sid), sid
            path = work / f"range-{sid}"
            path.write_bytes(compressed)
            blocks.append(path)
            if payload:
                sock.sendall(frame(8, 0, sid, struct.pack("!I", len(payload))))
                assert receive(sock) == (0, 1, sid, payload), sid
    decoded = subprocess.check_output([inspect, *blocks]).split(b"\n\n")
    assert decoded.pop() == b"" and len(decoded) == len(cases)
    for block, (method, _, status, content_range, payload) in zip(decoded, cases):
        expected = [b":status\t" + str(status).encode()]
        if content_range:
            expected.append(b"content-range\t" + content_range)
        if status != 304:
            if status != 416:
                expected.append(b"content-type\ttext/plain")
            expected.append(b"content-length\t" + str(len(body if method == b"HEAD" else payload)).encode())
        if status in (200, 206, 304):
            expected.append(b"etag\t" + tag)
        assert block.splitlines() == expected, (block, expected)


def exercise_routes(work):
    src = source.parents[2] / "src"
    program = ["--package", src / "package.nlpkg", src / "h2_local.lsyn"]
    manifest = work / "sites.json"
    beta = work / "beta.json"
    beta.write_text(json.dumps([{"path": "/", "body": "Beta"}]))
    sites = [
        dict(host="alpha.test", owner="alice", proof=dict(token="abc", answer="abc.xyz"),
             routes=[dict(path="/", body="雪"), dict(path="/status", body="ready"),
                     dict(path="/a%2Fb%3Fc", body="encoded")]),
        dict(host="beta.test", owner="bob", file=str(beta)),
        dict(host="[2001:0DB8:0:0:0:0:0:1]", owner="alice", routes=[dict(path="/", body="IPv6")]),
    ]
    inspect = work / "inspect"
    subprocess.run([cli, "build", "-O2", source.with_name("inspect_headers.lsyn"), inspect], check=True)
    app = work / "routed"
    subprocess.run([cli, "build", "--package", program[1], "-O2", program[2], app], check=True)
    alias = dict(host="[2001:db8::1]", owner="bob", routes=[])
    manifest.write_text(json.dumps(sites + [alias]))
    invalid = subprocess.run([app, manifest], capture_output=True, timeout=5)
    assert invalid.returncode == 3 and not invalid.stdout
    manifest.write_text(json.dumps(sites))
    for command in [[cli, "start", *program], [cli, "start-jit", *program], [app]]:
        with subprocess.Popen([*command, manifest], stdout=subprocess.PIPE) as server:
            try:
                host, port = server.stdout.readline().strip().split(b":")
                assert host == b"127.0.0.1"
                addr = ("127.0.0.1", int(port))
                routed(addr)
                conditional(addr, work, inspect)
                ranges(addr, work, inspect)
                reload_routes(addr, server, manifest, sites)
            finally:
                server.terminate()


with tempfile.TemporaryDirectory() as work:
    exercise_routes(Path(work))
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
