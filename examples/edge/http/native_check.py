"""Test Edge without a gateway or TLS tooling."""
from pathlib import Path
import http.client
import hashlib
from contextlib import ExitStack
import resource
import json
import os
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

root = Path(__file__).resolve().parents[1]
cli = Path(sys.argv[1]).resolve()
source = root / "src/worker.lsyn"


def tag(data):
    return '"' + hashlib.sha256(data).hexdigest() + '"'


def gateway_replies(cmd, cwd):
    # The gateway still receives numeric JSON status codes on the line protocol.
    cases = [("alpha.test", "/", 200, "Hello, 雪"),
             ("alpha.test", "/.well-known/acme-challenge/abc", 200, "abc.xyz"),
             ("alpha.test", "/missing", 404, "Not found"),
             ("missing.test", "/", 421, "Unknown site")]
    rows = "".join(json.dumps(dict(host=host, path=path, managed=False, proof=None)) + "\n"
                   for host, path, _, _ in cases)
    result = subprocess.run([*cmd, "sites.json"], cwd=cwd, input=rows, text=True,
                            capture_output=True, check=True, timeout=15)
    ready, *replies = map(json.loads, result.stdout.splitlines())
    assert ready["status"] == 0 and not result.stderr, result
    assert replies == [dict(status=status, body=body) for _, _, status, body in cases], replies


def shared_listener(app, cwd):
    # No implicit bind or promotion of an arbitrary descriptor to a server.
    cmd = [app, "--http-inherited", "sites.json"]
    def reject(value, descriptors=()):
        env = dict(os.environ, SYNTREL_LISTEN_FD=value)
        proc = subprocess.run(cmd, pass_fds=descriptors, cwd=cwd, env=env,
                              capture_output=True, timeout=5)
        assert proc.returncode == 8 and not proc.stdout, proc

    for bad in ("", "0", "1", "2", "-1", "3x", "999999999999999"):
        reject(bad)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        sock.setblocking(False)
        reject(str(sock.fileno()), (sock.fileno(),))
        sock.listen()
        sock.setblocking(True)
        reject(str(sock.fileno()), (sock.fileno(),))
    with socket.socket(type=socket.SOCK_DGRAM) as sock:
        sock.setblocking(False)
        reject(str(sock.fileno()), (sock.fileno(),))

    # Three simultaneous keep-alive connections with a per-process limit of
    # one prove that three distinct reactors actually accepted requests.
    if len(sys.argv) > 2:
        launcher = Path(sys.argv[2]).resolve()
    else:
        launcher = cwd / "edge-workers"
        subprocess.run(["cc", "-std=c11", "-O2", root / "http/workers.c", "-o", launcher], check=True)
    for count in ("0", "-1", "invalid"):
        proc = subprocess.run([launcher, app, "sites.json", "--workers", count], cwd=cwd,
                              capture_output=True, timeout=5)
        assert proc.returncode == 64 and not proc.stdout
    proc = subprocess.run([launcher, app, "missing.json", "--workers", "2"], cwd=cwd,
                          capture_output=True, timeout=10)
    assert proc.returncode == 1 and not proc.stdout
    group = [launcher, app, "sites.json", "--workers", "3", "--max-connections", "1"]
    with ExitStack() as stack:
        supervisor = stack.enter_context(subprocess.Popen(group, cwd=cwd, stdout=subprocess.PIPE))
        def stop():
            supervisor.terminate()
            assert supervisor.wait(timeout=5) == 0
        stack.callback(stop)
        assert select.select([supervisor.stdout], [], [], 10)[0]
        ready = supervisor.stdout.readline()
        assert ready.startswith(b"127.0.0.1:"), ready
        addr = ("127.0.0.1", int(ready.split(b":")[1]))
        clients = [stack.enter_context(socket.create_connection(addr, timeout=3)) for _ in range(3)]
        def body(client):
            client.sendall(b"GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n")
            response = http.client.HTTPResponse(client)
            response.begin()
            assert response.status == 200
            payload = response.read()
            assert response.getheader("ETag") == tag(payload)
            return payload
        manifest = cwd / "sites.json"
        initial = manifest.read_bytes()
        def publish(value):
            tmp = cwd / "shared.tmp"
            tmp.write_bytes(value)
            tmp.replace(manifest)
        for client in clients:
            assert body(client) == "Hello, 雪".encode()
        publish(json.dumps([{"host": "alpha.test", "owner": "operator",
                             "routes": [{"path": "/", "body": "shared"}]}]).encode())
        deadline = time.monotonic() + 5
        for client in clients:
            while body(client) != b"Hello, shared":
                assert time.monotonic() < deadline
                time.sleep(.02)
        publish(initial)
    # The launcher must reap children and release the listening socket.
    with socket.socket() as check:
        check.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        check.bind(addr)
        check.listen()
    subprocess.run([sys.executable, "-B", Path(__file__).with_name("soak_connections.py"),
                    app, "--launcher", launcher, "--rounds", "12", "--expire"], check=True, timeout=30)


def invalid_startup(app, cwd):
    route = {"path": "/", "body": "ok"}
    # Routes can precede the owner. Never announce readiness on a partial grant.
    site = {"routes": [route], "host": "alpha.test", "owner": "operator"}
    path = cwd / "bad.json"
    cases = [
        ([dict(site, extra=True)], 2),
        ([dict(site, routes=[dict(route, body=42)])], 2),
        ([site, site], 3),
        ([dict(site, owner="")], 3),
        ([dict(site, file="site.json")], 4),
        ([{"host": "alpha.test", "owner": "operator", "file": "missing.json"}], 4),
        ([dict(site, routes=[route, route])], 5),
        ([dict(site, routes=[dict(route, path="bad")])], 5),
        ([dict(site, proof={"token": "abc", "answer": "wrong"})], 7),
    ]
    for entries, status in cases:
        path.write_text(json.dumps(entries))
        result = subprocess.run([app, "--http-local", path], cwd=cwd, capture_output=True, timeout=5)
        assert result.returncode == status and not result.stdout, (entries, result)


def connection_limit(app, cwd):
    cmd = [app, "--http-local", "sites.json", "--max-connections"]
    for bad in ("-1", "4294967296", "invalid"):
        assert subprocess.run([*cmd, bad], cwd=cwd, timeout=5).returncode == 64
    proc = subprocess.Popen([*cmd, "1"], cwd=cwd, stdout=subprocess.PIPE)
    try:
        assert select.select([proc.stdout], [], [], 10)[0]
        address = ("127.0.0.1", int(proc.stdout.readline().split(b":")[1]))
        request = b"GET / HTTP/1.1\r\nHost: beta.test\r\n\r\n"

        def verify(client):
            reply = http.client.HTTPResponse(client)
            reply.begin()
            assert reply.status == 200 and reply.read() == b"Hello, Beta"

        with socket.create_connection(address, timeout=3) as first:
            first.sendall(request)
            verify(first)
            with socket.create_connection(address, timeout=3) as waiting:
                waiting.sendall(request)
                first.sendall(request)
                verify(first)
                assert not select.select([waiting], [], [], 0.1)[0]
                first.shutdown(socket.SHUT_WR)
                verify(waiting)
    finally:
        proc.terminate()
        proc.wait(timeout=10)


def ranges(port, cwd, run_client):
    full = "Hello, 雪".encode()
    base = b"GET / HTTP/1.1\r\nHost: alpha.test\r\n"
    etag = tag(full).encode()
    match = b"If-None-Match: " + etag
    required = b"If-Match: " + etag
    cases = [
        (required, 200, full, None),
        (b"If-Match: W/" + etag, 412, b"", None),
        (b"If-Match: " + etag.upper(), 412, b"", None),
        (b'If-Match: "other,tag", W/' + etag + b"\r\niF-mAtCh:\t" + etag, 200, full, None),
        (b'If-Match: "stale"\r\n' + match + b"\r\nRange: bytes=99-", 412, b"", None),
        (match + b'\r\nIf-Match: "stale"', 412, b"", None),
        (required + b"\r\n" + match, 304, b"", None),
        (b"If-Match: *\r\nRange: bytes=0-1", 206, full[:2], b"bytes 0-1/10"),
        (required + b'\r\nIf-Range: "other"\r\nRange: bytes=2-', 200, full, None),
        (required + b'\r\nIf-Match: *', 400, b"", None),
        (required + b', "bad', 400, b"", None),
        (match, 304, b"", None),
        (b'If-None-Match: ,, "a,b", "", W/' + etag + b' ,\t', 304, b"", None),
        (b'If-None-Match: "abc\\"\r\nif-none-match:\tW/' + etag, 304, b"", None),
        (b"If-None-Match: *\r\nRange: bytes=99-", 304, b"", None),
        (match + b"\r\nRange: bytes=0-1\r\nIf-Range: " + etag, 304, b"", None),
        (b"If-None-Match: " + etag.upper() + b"\r\nRange: bytes=0-1", 206, full[:2], b"bytes 0-1/10"),
        (match + b', "unfinished', 200, full, None),
        (match + b'\r\nIf-None-Match: *', 200, full, None),
        (b'If-None-Match: *, ' + etag, 200, full, None),
        (b'If-None-Match: w/' + etag, 200, full, None),
        (b'If-None-Match: "bad space", ' + etag, 200, full, None),
        (b"Range: bytes=1-2\r\nIf-Range:\t" + etag + b" ", 206, full[1:3], b"bytes 1-2/10"),
        (b"If-Range: " + etag + b"\r\nRange: bytes=99-", 416, b"", b"bytes */10"),
        (b"Range: bytes=99-\r\nIf-Range: " + etag.upper(), 200, full, None),
        (b"Range: bytes=1-2\r\nIf-Range: W/" + etag, 200, full, None),
        (b"Range: bytes=1-2\r\nIf-Range: " + etag + b"\r\nif-range: " + etag, 200, full, None),
        (b"Range: bytes=1-2\r\nIf-Range: Sun, 06 Nov 1994 08:49:37 GMT", 200, full, None),
        (b"Range: bytes=0-4", 206, b"Hello", b"bytes 0-4/10"),
        (b"rAnGe:\tBYTES=8-8 ", 206, full[8:9], b"bytes 8-8/10"),
        (b"Range: bytes=7-", 206, full[7:], b"bytes 7-9/10"),
        (b"Range: bytes=-1", 206, full[-1:], b"bytes 9-9/10"),
        (b"Range: bytes=9-999", 206, full[9:], b"bytes 9-9/10"),
        (b"Range: bytes=10-", 416, b"", b"bytes */10"),
        (b"Range: bytes=-0", 416, b"", b"bytes */10"),
        (b"Range: bytes=3-1", 200, full, None),
        (b"Range: bytes=0-1,4-5", 200, full, None),
        (b"Range: bytes=0-1\r\nIf-Range: \"old\"", 200, full, None),
        (b"Range: bytes=1-2\r\nRANGE: bytes=4-6", 200, full, None),
    ]
    cases.append((match, 304, b"", None))
    # Fragment the first header, then cross the worker's batch boundary.
    requests = [base + field + b"\r\n\r\n" for field, *_ in cases]
    requests[-1] = requests[-1][:-2] + b"Connection: close\r\n\r\n"
    with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
        sock.sendall(requests[0][:-5])
        assert not select.select([sock], [], [], 0.02)[0]
        sock.sendall(requests[0][-5:] + b"".join(requests[1:]))
        with sock.makefile("rb") as stream:
            for _, status, expected, content_range in cases:
                line = stream.readline()
                assert line.startswith(f"HTTP/1.1 {status} ".encode()), line
                if status == 412:
                    assert line == b"HTTP/1.1 412 Precondition Failed\r\n"
                headers = http.client.parse_headers(stream)
                assert headers.get("Content-Range") == (content_range.decode() if content_range else None), headers
                if status == 304:
                    assert "Content-Length" not in headers and "Transfer-Encoding" not in headers
                else:
                    assert int(headers["Content-Length"]) == len(expected)
                if status in (200, 206, 304):
                    assert headers.get_all("ETag") == [etag.decode()]
                assert stream.read(len(expected)) == expected
            assert not stream.read(1)
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    proof = "/.well-known/acme-challenge/abc"
    try:
        for method, path, value, status, expected in [
            ("HEAD", "/", "W/" + tag(full), 412, b""),
            ("HEAD", "/", tag(full), 200, b""),
            ("GET", "/missing", "*", 404, b"Not found"),
            ("GET", proof, tag(full), 412, b""),
            ("GET", proof, "*", 200, b"abc.xyz"),
        ]:
            conn.request(method, path, headers={"Host": "alpha.test", "If-Match": value})
            reply = conn.getresponse()
            assert reply.status == status and reply.read() == expected, (method, path, reply.status)
    finally:
        conn.close()
    for method, path, status in [("HEAD", "/", 304), ("GET", "/missing", 404),
                                 ("GET", "/.well-known/acme-challenge/abc", 304)]:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        try:
            conn.request(method, path, headers={"Host": "alpha.test", "If-None-Match": "*"})
            reply = conn.getresponse()
            assert reply.status == status, (method, path, reply.status)
            assert reply.getheader("ETag") == (tag(full) if path == "/" else None)
            assert reply.read() == (b"" if status == 304 else b"Not found")
        finally:
            conn.close()
    for method, path, status in [("HEAD", "/", 200), ("GET", "/missing", 404)]:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        try:
            conn.request(method, path, headers={"Host": "alpha.test", "Range": "bytes=0-1"})
            reply = conn.getresponse()
            assert reply.status == status and reply.getheader("Content-Range") is None
            if method == "HEAD":
                assert int(reply.getheader("Content-Length")) == len(full)
                assert reply.getheader("ETag") == tag(full)
            assert reply.read() == (b"" if method == "HEAD" else b"Not found")
        finally:
            conn.close()
    if run_client:
        expected = cwd / "complete"
        expected.write_bytes(full)
        client = cwd / "range-client"
        subprocess.run([cli, "build", "-O2", root / "http/reference/client.lsyn", client], check=True, timeout=60)
        result = subprocess.run([client, str(port), "4", expected, "0.05s", "threads", "2",
                                 "pipeline", "4", "range", "6", "8"], capture_output=True, timeout=20)
        assert not result.returncode and int(result.stdout.split(b",")[0]) > 0, result


def exercise(cmd, cwd):
    proc = subprocess.Popen([*cmd, "--http-local", "sites.json"], cwd=cwd,
                            stdout=subprocess.PIPE)
    try:
        assert select.select([proc.stdout], [], [], 30)[0]
        address = proc.stdout.readline().decode().strip()
        assert address.startswith("127.0.0.1:"), (address, proc.poll())
        port = int(address.split(":")[1])

        ranges(port, cwd, len(cmd) == 1)

        def request(*parts, head=False):
            with socket.create_connection(("127.0.0.1", port), timeout=10) as client:
                if parts[-1].endswith(b"\r\n\r\n"):
                    parts = (*parts[:-1], parts[-1][:-2] + b"Connection: close\r\n\r\n")
                for part in parts:
                    client.sendall(part)
                # Every request here is framed and asks for Connection: close.
                # A fast peer can already be closed when shutdown runs on Linux.
                reply = http.client.HTTPResponse(client, method="HEAD" if head else "GET")
                reply.begin()
                assert reply.getheader("Connection") == "close"
                if head:
                    assert int(reply.getheader("Content-Length")) == len("Hello, 雪".encode())
                return reply.status, reply.read().decode()

        assert request(b"GET /?a=1 HTTP/1.1\r\nhO", b"st: AlPhA.TEST:80\r\n\r\n") == (200, "Hello, 雪")
        assert request(b"HEAD / HTTP/1.1\r\nHost: alpha.test\r\n\r\n", head=True) == (200, "")
        assert request(b"GET / HTTP/1.1\r\nHost: beta.test\r\n\r\n") == (200, "Hello, Beta")
        assert request(b"GET / HTTP/1.1\r\nHost: unknown.test\r\n\r\n")[0] == 421
        assert request(b"GET /no HTTP/1.1\r\nHost: alpha.test\r\n\r\n")[0] == 404
        assert request(b"POST / HTTP/1.1\r\nHost: alpha.test\r\n\r\n")[0] == 405
        for fields in (b"Host: alpha.test\r\nHOST: beta.test", b"Host: alpha.test:abc",
                       b"X: 1", b"Host: alpha.test\r\nContent-Length: 1", b"Host: \xff",
                       b"Host: alpha.test\r\nX: " + b"a" * 16350):
            assert request(b"GET / HTTP/1.1\r\n" + fields + b"\r\n\r\n")[0] == 400
        for target in (b"/a%", b"/?bad=%FG", b"/x[1]", b"/%00%"):
            assert request(b"GET " + target + b" HTTP/1.1\r\nHost: alpha.test\r\n\r\n")[0] == 400
        assert request(b"GET /a%2Fb%3Fc?keep=/?%25 HTTP/1.1\r\nHost: alpha.test\r\n\r\n") == (200, "Hello, encoded")
        assert request(b"GET /a/b?c HTTP/1.1\r\nHost: alpha.test\r\n\r\n")[0] == 404
        # Absolute-form selects the URI authority, while Host remains mandatory.
        assert request(b"GET http://beta.test HTTP/1.1\r\nHost: alpha.test\r\n\r\n") == (200, "Hello, Beta")
        assert request(b"GET HTTP://ALPHA.test:80/a%2Fb%3Fc?q=1 HTTP/1.1\r\nHost: beta.test\r\n\r\n") == (200, "Hello, encoded")
        assert request(b"GET http://unknown.test/ HTTP/1.1\r\nHost: alpha.test\r\n\r\n")[0] == 421
        for fields in (b"X: a", b"Host: a\r\nHost: b", b"Host: a:bad"):
            assert request(b"GET http://alpha.test/ HTTP/1.1\r\n" + fields + b"\r\n\r\n")[0] == 400
        # Losing one client during a read must not stop the next accept.
        with socket.create_connection(("127.0.0.1", port), timeout=10) as aborted:
            aborted.sendall(b"GET / HTTP/1.1")
            aborted.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        for host, status in ((b"alpha.test", 200), (b"beta.test", 404)):
            result = request(b"GET /.well-known/acme-challenge/abc HTTP/1.1\r\nHost: " + host + b"\r\n\r\n")
            assert result[0] == status and (status != 200 or result[1] == "abc.xyz"), result
        # Incomplete headers must not block a complete request.
        with socket.create_connection(("127.0.0.1", port), timeout=5) as slow:
            slow.sendall(b"GET / HTTP/1.1\r\nHo")
            with socket.create_connection(("127.0.0.1", port), timeout=2) as fast:
                fast.sendall(b"GET / HTTP/1.1\r\nHost: beta.test\r\n\r\n")
                first = http.client.HTTPResponse(fast)
                first.begin()
                assert first.getheader("Connection") == "keep-alive"
                assert first.read() == b"Hello, Beta"
                fast.sendall(b"GET /no HTTP/1.1\r\nHost: beta.test\r\n\r\n"
                             b"GET / HTTP/1.1\r\nHost: alpha.test\r\nConnection: keep-alive, CLOSE\r\n\r\n"
                             b"GET / HTTP/1.1\r\nHost: beta.test\r\n\r\n")
                replies = bytearray()
                while chunk := fast.recv(4096):
                    replies.extend(chunk)
                assert replies.count(b"HTTP/1.1 ") == 2, replies
                assert replies.startswith(b"HTTP/1.1 404 ") and b"Not foundHTTP/1.1 200 " in replies, replies
                assert replies.endswith("Hello, 雪".encode()), replies
            slow.sendall(b"st: alpha.test\r\nConnection: close\r\n\r\n")
            response = http.client.HTTPResponse(slow)
            response.begin()
            assert response.read() == "Hello, 雪".encode()
        # Flush successful responses before a protocol error. No requests
        # beyond the error may be answered, even across a batch boundary.
        good = b"GET / HTTP/1.1\r\nHost: beta.test\r\n\r\n"
        for count, bad, code in ((7, b"GET / HTTP/1.1\r\n\r\n", 400),
                                 (9, good.replace(b"GET", b"POST"), 405)):
            with socket.create_connection(("127.0.0.1", port), timeout=5) as conn:
                conn.sendall(good * count + bad + good)
                with conn.makefile("rb") as stream:
                    for status in [200] * count + [code]:
                        assert stream.readline().split()[1] == str(status).encode()
                        headers = http.client.parse_headers(stream)
                        body = stream.read(int(headers["Content-Length"]))
                        if status == 200:
                            assert body == b"Hello, Beta"
                        else:
                            assert headers["Connection"] == "close"
                    assert stream.read() == b""
        # A partial next request can already be in the first read. Finish
        # it across the terminator after the first response has been sent.
        with socket.create_connection(("127.0.0.1", port), timeout=5) as conn:
            conn.sendall(b"GET / HTTP/1.1\r\nHost: beta.test\r\n\r\n"
                         b"GET / HTTP/1.1\r\nHost: alpha.test\r\nConnection: close\r\n\r")
            first = http.client.HTTPResponse(conn)
            first.begin()
            assert first.status == 200 and first.read() == b"Hello, Beta"
            conn.sendall(b"\n")
            second = http.client.HTTPResponse(conn)
            second.begin()
            assert second.status == 200 and second.read() == "Hello, 雪".encode()
        # Commit a generation by renaming only the operator manifest.
        manifest_path = cwd / "sites.json"
        original = json.loads(manifest_path.read_text())
        def notify(expected):
            assert select.select([proc.stdout], [], [], 5)[0], "no reload notification"
            actual = proc.stdout.readline()
            assert actual == expected + b"\n", actual

        def replace_manifest(entries):
            candidate = cwd / "sites.next"
            candidate.write_text(json.dumps(entries))
            candidate.replace(manifest_path)

        def publish(entries, expected):
            replace_manifest(entries)
            notify(expected)

        # The same client should survive a rejected and a successful publication.
        keep = http.client.HTTPConnection(address, timeout=4)
        try:
            def get(host, path="/"):
                keep.request("GET", path, headers={"Host": host})
                res = keep.getresponse()
                return res.status, res.read().decode()
            assert get("alpha.test") == (200, "Hello, 雪")
            def pipeline(body, repeats=1):
                wire = b"%s / HTTP/1.1\r\nHost: alpha.test\r\n\r\n"
                methods = (b"GET", b"HEAD", b"GET") * repeats
                requests = b"".join(wire % method for method in methods)
                keep.sock.sendall(requests[:-1])
                with keep.sock.makefile("rb") as stream:
                    for index, method in enumerate(methods):
                        if index == len(methods) - 1:
                            keep.sock.sendall(requests[-1:])
                        expected = body if method == b"GET" else b""
                        assert stream.readline() == b"HTTP/1.1 200 OK\r\n"
                        headers = http.client.parse_headers(stream)
                        assert headers.get_all("Content-Length") == [str(len(body))]
                        assert headers.get_all("ETag") == [tag(body)]
                        assert headers["Connection"] == "keep-alive"
                        assert stream.read(len(expected)) == expected
            pipeline("Hello, 雪".encode(), 180)
            before = keep.sock
            challenge = "/.well-known/acme-challenge/abc"
            new = [dict(original[0], file="alpha-v2.json"), dict(original[1], file="beta-v2.json")]
            del new[0]["proof"]
            (cwd / "alpha-v2.json").write_text('[{"path":"/","body":"updated"}]')
            (cwd / "beta-v2.json").write_text('[{"path":"/","body":"broken","typo":1}]')
            publish(new, b"rejected")
            assert get("alpha.test") == (200, "Hello, 雪")
            assert get("alpha.test", challenge) == (200, "abc.xyz")
            assert get("beta.test") == (200, "Hello, Beta")
            (cwd / "beta-v2.json").write_text('[{"path":"/","body":"new beta"}]')
            # A header started before publication is routed only once complete.
            with socket.create_connection(("127.0.0.1", port), timeout=4) as partial:
                partial.sendall(b"GET /.well-known/acme-challenge/abc HTTP/1.1\r\nHost: alpha.")
                assert get("alpha.test", challenge) == (200, "abc.xyz")
                replace_manifest(new)
                deadline = time.monotonic() + 4
                seen_new = False
                while not select.select([proc.stdout], [], [], 0)[0]:
                    assert time.monotonic() < deadline, "reload starved by HTTP traffic"
                    reply = get("alpha.test")
                    if reply == (200, "Hello, updated"):
                        seen_new = True
                    else:
                        assert not seen_new and reply == (200, "Hello, 雪"), reply
                notify(b"reloaded")
                partial.sendall(b"test\r\nConnection: close\r\n\r\n")
                res = http.client.HTTPResponse(partial)
                res.begin()
                assert res.status == 404 and res.read() == b"Not found"
            assert get("alpha.test") == (200, "Hello, updated")
            pipeline(b"Hello, updated")
            for validator, code, payload in [(tag("Hello, 雪".encode()), 200, b"Hello, updated"),
                                             (tag(b"Hello, updated"), 206, b"upd")]:
                keep.request("GET", "/", headers={"Host": "alpha.test", "Range": "bytes=7-9", "If-Range": validator})
                reply = keep.getresponse()
                assert reply.status == code and reply.getheader("ETag") == tag(b"Hello, updated")
                assert reply.read() == payload
                keep.request("GET", "/", headers={"Host": "alpha.test", "Range": "bytes=7-9", "If-Match": validator})
                reply = keep.getresponse()
                assert reply.status == (412 if code == 200 else 206)
                assert reply.read() == (b"" if code == 200 else payload)
            # Same encoded size across hosts and generations. Only the header
            # is reusable, and HEAD must leave no extra bytes on the socket.
            long_body = "雪" * 6000
            (cwd / "beta-v2.json").write_text(json.dumps([
                {"path": "/", "body": "changed"}, {"path": "/long", "body": long_body}
            ]))
            publish(new, b"reloaded")
            assert get("beta.test") == (200, "Hello, changed")
            assert get("beta.test", "/long") == (200, "Hello, " + long_body)
            assert get("beta.test", "/missing") == (404, "Not found")
            # A large body must survive fallback between two short replies.
            keep.sock.sendall(good + good.replace(b" / ", b" /long ") + good)
            with keep.sock.makefile("rb") as stream:
                for expected in [b"Hello, changed", ("Hello, " + long_body).encode(), b"Hello, changed"]:
                    assert stream.readline() == b"HTTP/1.1 200 OK\r\n"
                    headers = http.client.parse_headers(stream)
                    assert int(headers["Content-Length"]) == len(expected)
                    assert stream.read(len(expected)) == expected
            keep.request("HEAD", "/", headers={"Host": "alpha.test"})
            head = keep.getresponse()
            assert head.status == 200 and head.getheader("Content-Length") == "14"
            assert head.read() == b""
            assert get("alpha.test") == (200, "Hello, updated")
            (cwd / "beta-v2.json").write_text('[{"path":"/","body":"new beta"}]')
            publish(new, b"reloaded")
            assert get("beta.test") == (200, "Hello, new beta")
            assert get("alpha.test", challenge)[0] == 404
            manifest_path.unlink()
            notify(b"rejected")
            assert get("alpha.test") == (200, "Hello, updated")
            publish([original[1]], b"reloaded")
            assert get("alpha.test")[0] == 421
            assert get("beta.test") == (200, "Hello, Beta")
            assert before is not None and keep.sock is before
        finally:
            keep.close()
        # With no requests, the wait must still wake up and observe a replacement.
        publish(original, b"reloaded")
        assert request(b"GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n") == (200, "Hello, 雪")
        # Publish exactly the routes that passed validation, without references
        # to mutable input files. Only replacing the operator snapshot is visible.
        draft = cwd / "draft.json"
        def pack(entries, code):
            draft.write_text(json.dumps(entries))
            result = subprocess.run([*cmd, "--publish", draft.name, manifest_path.name],
                                    capture_output=True, cwd=cwd, timeout=30)
            assert result.returncode == code and not result.stderr, result
            if code == 0:
                assert json.loads(result.stdout) == "published 2 sites"

        saved = manifest_path.read_bytes()
        pack([original[0], dict(original[1], routes=[])], 4)
        pack([original[0], dict(original[1], file=None)], 4)
        assert manifest_path.read_bytes() == saved
        pack(new, 0)
        notify(b"reloaded")
        published = manifest_path.read_bytes()
        assert all("file" not in entry and "routes" in entry for entry in json.loads(published))
        (cwd / "alpha-v2.json").unlink()
        pack(new, 4)
        assert manifest_path.read_bytes() == published
        assert request(b"GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n") == (200, "Hello, updated")
        pack(original, 0)
        notify(b"reloaded")
        assert request(b"GET /.well-known/acme-challenge/abc HTTP/1.1\r\nHost: alpha.test\r\n\r\n") == (200, "abc.xyz")
        publish(original, b"reloaded")
        if len(cmd) == 1:
            # Pin the old generation across a partial send. A small receive
            # window prevents the server from draining the whole response.
            large = "a" * (4 * 1024 * 1024)
            publish([{"host": "alpha.test", "owner": "alice",
                      "routes": [{"path": "/", "body": large}]}], b"reloaded")
            with socket.socket() as blocked:
                blocked.settimeout(5)
                blocked.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
                blocked.connect(("127.0.0.1", port))
                blocked.sendall(b"GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n")
                first = http.client.HTTPResponse(blocked)
                first.begin()
                assert first.status == 200 and first.read(7) == b"Hello, "
                publish(original, b"reloaded")
                assert request(b"GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n") == (200, "Hello, 雪")
                assert first.getheader("ETag") == tag(b"Hello, " + large.encode())
                assert first.read() == large.encode()
                blocked.sendall(b"GET / HTTP/1.1\r\nHost: alpha.test\r\nConnection: close\r\n\r\n")
                second = http.client.HTTPResponse(blocked)
                second.begin()
                assert second.status == 200 and second.read() == "Hello, 雪".encode()
        print(cmd[1] if len(cmd) > 1 else "AOT", "passed")
    finally:
        if proc.poll() is None:
            proc.terminate()
        proc.wait(timeout=10)


def superseded_snapshot(cwd):
    # Test-only barrier just after the first grant. Queue a request while the
    # next candidate is incomplete, then replace the manifest mid-build.
    tree = cwd / "src"
    shutil.copytree(root / "src", tree)
    instrumented = tree / "reload.lsyn"
    code = instrumented.read_text()
    marker = "        # Alternate one grant"
    assert code.count(marker) == 1
    barrier = """        if (draft.hosts.length() == 1 or draft.hosts.length() == 5) and draft.hosts[0] == "stale.test":
            ignore stdout.write_line("building")
            for line in stdin.lines():
                ignore line
                break
"""
    code = code.replace(marker, barrier + marker)
    route_barrier = """if entry.path == "/pause1" or entry.path == "/pause5":
    ignore stdout.write_line("route")
    for line in stdin.lines():
        ignore line
        break
"""
    hash_barrier = route_barrier.replace('entry.path == "/pause1" or entry.path == "/pause5"',
                                         'entry.path == "/hash"').replace('"route"', '"hash"')
    # Pause inside the digest loop and at the common end of each route.
    lines = []
    routes, grants = code.split(marker)
    assert routes.count("yield_route(server,") == 2
    for line in routes.splitlines(keepends=True):
        if line.strip().startswith("yield_route(server,"):
            indent = line[:len(line) - len(line.lstrip())]
            pause = hash_barrier if lines[-1].strip() == "while item.step():" else route_barrier
            lines.extend(indent + item for item in pause.splitlines(keepends=True))
        lines.append(line)
    instrumented.write_text("".join(lines) + marker + grants)
    app = cwd / "instrumented"
    subprocess.run([cli, "build", tree / "worker.lsyn", app], check=True, timeout=90)
    path = cwd / "sites.json"
    original = path.read_bytes()
    def replace(data):
        tmp = cwd / "next.json"
        tmp.write_text(json.dumps(data))
        tmp.replace(path)
    def grant(host, body):
        return {"host": host, "owner": "operator", "routes": [{"path": "/", "body": body}]}

    server = subprocess.Popen([app, "--http-local", path], cwd=cwd,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
    try:
        def notice():
            assert select.select([server.stdout], [], [], 10)[0], "no progress"
            return server.stdout.readline().strip()
        address = notice().decode()
        with socket.create_connection(("127.0.0.1", int(address.split(":")[1])), timeout=5) as conn:
            request = b"GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n"
            def answer():
                reply = http.client.HTTPResponse(conn)
                reply.begin()
                assert reply.status == 200
                body = reply.read()
                assert reply.getheader("ETag") == tag(body)
                return body
            conn.sendall(request)
            assert answer() == "Hello, 雪".encode()
            replace([grant("stale.test", "draft"), grant("alpha.test", "stale")] +
                    [grant(f"pending{i}.test", "pending") for i in range(4)])
            assert notice() == b"building"
            conn.sendall(request)
            server.stdin.write(b"continue\n")
            assert notice() == b"building"
            # The worker is blocked at grant five. This response must already
            # have been sent while the new alpha.test was in the draft.
            assert answer() == "Hello, 雪".encode()
            replace([grant("alpha.test", "newest")])
            server.stdin.write(b"continue\n")
            assert notice() == b"reloaded"
            conn.sendall(request)
            assert answer() == b"Hello, newest"
            replace([grant("alpha.test", "partial"), grant("alpha.test", "duplicate")])
            assert notice() == b"rejected"
            conn.sendall(request)
            assert answer() == b"Hello, newest"
            candidate = grant("alpha.test", "partial")
            candidate["routes"].append({"path": "/hash", "body": "雪" * 40000})
            replace([candidate])
            assert notice() == b"hash"
            conn.sendall(request)
            # Reading and writing may require separate network events.
            for _ in range(4):
                server.stdin.write(b"continue\n")
                assert notice() == b"hash"
            assert answer() == b"Hello, newest"
            replace([grant("alpha.test", "fresh")])
            server.stdin.write(b"continue\n")
            assert notice() == b"reloaded"
            conn.sendall(request)
            previous = b"Hello, fresh"
            assert answer() == previous
            for inline in (True, False):
                version = "inline" if inline else "external"
                routes = [{"path": "/", "body": version}] + [
                    {"path": f"/pause{i}", "body": "unused"} for i in range(1, 6)]
                if inline:
                    # Include metadata after the nested array.
                    replace([{"routes": routes, "host": "alpha.test", "owner": "operator"}])
                else:
                    (cwd / "slow.json").write_text(json.dumps(routes))
                    replace([{"file": "slow.json", "owner": "operator", "host": "alpha.test"}])
                assert notice() == b"route"
                conn.sendall(request)
                server.stdin.write(b"continue\n")
                assert notice() == b"route"
                assert answer() == previous
                server.stdin.write(b"continue\n")
                assert notice() == b"reloaded"
                conn.sendall(request)
                previous = ("Hello, " + version).encode()
                assert answer() == previous
            for invalid in ({"routes": [{"path": "/", "body": "wrong"}], "typo": 1},
                            {"routes": [{"path": "/", "body": "wrong"}] * 2},
                            {"routes": [{"path": "/.well-known/acme-challenge/reserved", "body": "x"}]},
                            {"routes": [], "file": "slow.json"}):
                replace([dict(invalid, host="alpha.test", owner="operator")])
                assert notice() == b"rejected"
                conn.sendall(request)
                assert answer() == previous
        print("superseded generation, per-route service and late rejection passed")
    finally:
        if server.poll() is None:
            server.terminate()
        server.wait(timeout=10)
        path.write_bytes(original)


def descriptor_pressure(app, cwd):
    # The reduced limit applies only to this child. The harness keeps its own limit.
    def lower_limit():
        _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        resource.setrlimit(resource.RLIMIT_NOFILE, (32, hard))

    proc = subprocess.Popen([app, "--http-local", "sites.json"], cwd=cwd,
                            stdout=subprocess.PIPE, preexec_fn=lower_limit)
    try:
        assert select.select([proc.stdout], [], [], 10)[0]
        port = int(proc.stdout.readline().split(b":")[1])
        address = ("127.0.0.1", port)
        with ExitStack() as stack:
            clients = [stack.enter_context(socket.create_connection(address, timeout=3))
                       for _ in range(40)]
            for client in clients:
                client.sendall(b"GET / HTTP/1.1\r\nHost: ")
            for client in clients:
                client.sendall(b"beta.test\r\nConnection: close\r\n\r\n")
                reply = http.client.HTTPResponse(client)
                reply.begin()
                assert reply.status == 200 and reply.read() == b"Hello, Beta"
        assert proc.poll() is None
        print("40 clients under a 32-descriptor server limit passed")
    finally:
        if proc.poll() is None:
            proc.terminate()
        proc.wait(timeout=10)


with tempfile.TemporaryDirectory() as work:
    cwd = Path(work)
    manifest = json.loads((root / "sites.json").read_text())
    manifest[0]["proof"] = {"token": "abc", "answer": "abc.xyz"}
    (cwd / "sites.json").write_text(json.dumps(manifest))
    (cwd / "site.json").write_text(json.dumps([{"path": "/", "body": "雪"},
                                               {"path": "/a%2Fb%3Fc", "body": "encoded"}]))
    (cwd / "beta.json").write_bytes((root / "beta.json").read_bytes())
    app = cwd / "edge"
    subprocess.run([cli, "build", source, app], check=True, timeout=90)
    for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
        gateway_replies(command, cwd)
    invalid_startup(app, cwd)
    shared_listener(app, cwd)
    for mode in ("start", "start-jit"):
        exercise([cli, mode, source], cwd)
    exercise([app], cwd)
    connection_limit(app, cwd)
    descriptor_pressure(app, cwd)
    subprocess.run([sys.executable, "-B", Path(__file__).with_name("soak_connections.py"),
                    app, "--rounds", "12", "--expire"], check=True, timeout=30)
    superseded_snapshot(cwd)
