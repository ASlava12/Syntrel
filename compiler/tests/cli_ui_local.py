"""Drive a real Syntrel dialog through loopback, including stale pages and fragmented forms."""
from contextlib import contextmanager
from http.client import HTTPResponse
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile
from urllib.parse import urlencode

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve().parents[2] / "examples/ui/dialog.lsyn"


@contextmanager
def dialog(*command):
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        try:
            assert select.select([process.stdout], [], [], 10)[0], "no dialog address"
            origin = process.stdout.readline().decode().strip()
            assert origin.startswith("http://127.0.0.1:"), (origin, process.poll())
            yield origin
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=5)
            errors = process.stderr.read()
            assert not errors, errors[:500]


def request(origin, path="/", body=None, *, extra="", host=None, sender=None, status=200, split=False):
    authority = origin[len("http://"):]
    method = "GET" if body is None else "POST"
    head = f"{method} {path} HTTP/1.1\r\nHost: {host or authority}\r\n{extra}"
    if body is not None:
        if sender != "":
            head += f"Origin: {sender or origin}\r\n"
        head += f"Content-Type: application/x-www-form-urlencoded\r\nContent-Length: {len(body)}\r\n"
    wire = (head + "\r\n").encode() + (body or b"")
    with socket.create_connection(("127.0.0.1", int(authority.split(":")[1])), timeout=8) as sock:
        if split:
            for byte in wire:
                sock.sendall(bytes([byte]))
        else:
            sock.sendall(wire)
        with HTTPResponse(sock) as reply:
            reply.begin()
            result = reply.read()
            assert reply.status == status, (path, status, reply.status, result[:128])
            assert int(reply.getheader("Content-Length")) == len(result)
            assert reply.getheader("Cache-Control") == "no-store"
            assert reply.getheader("Content-Security-Policy") == "frame-ancestors 'none'"
            if status == 303:
                assert reply.getheader("Location") == "/"
            return result.decode()


def exercise(origin):
    page = request(origin)
    assert "action='/send/0'" in page and "form-action 'self'" in page
    payload = urlencode({"message": "Привет 🌱 +%&= <b>"}).encode()
    request(origin, "/send/0", payload, split=True, status=303)
    page = request(origin)
    assert "Привет 🌱 +%&amp;= &lt;b&gt;" in page and "action='/send/1'" in page
    request(origin, "/send/0", payload, status=409)
    request(origin, "/clear/0", b"", status=409)
    assert request(origin) == page
    request(origin, "/clear/1", b"", status=303)
    assert "<article>" not in request(origin)


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "dialog"
    subprocess.run([cli, "build", "-O2", source, app], check=True, timeout=60)
    for mode in ("start", "start-jit"):
        with dialog(cli, mode, source) as origin:
            exercise(origin)
    with dialog(app) as origin:
        exercise(origin)
        page = request(origin)
        # Another peer can finish a request while the first header is incomplete.
        with socket.create_connection(("127.0.0.1", int(origin.split(":")[-1])), timeout=5) as partial:
            partial.sendall(b"GET / HT")
            assert request(origin) == page
        request(origin, host="other.test", status=403)
        for sender, status in [("null", 403), ("https://other.test", 403), ("", 400)]:
            request(origin, "/send/2", b"message=test", sender=sender, status=status)
        for extra in ("Host: other.test", "Origin: null", "Transfer-Encoding: chunked",
                      "Content-Length: 12", "Content-Type: text/plain", "Expect: 100-continue"):
            request(origin, "/send/2", b"message=test", extra=extra + "\r\n", status=400)
        for body in (b"", b"message=+++", b"message=%ff", b"message=%", b"message=%00",
                     b"other=x", b"message=a&message=b", b"message=" + b"x" * 4097):
            request(origin, "/send/2", body, status=400)
        request(origin, "/send/2", b"message=x", extra="X-Padding: " + "x" * 8300 + "\r\n", status=400)
        assert request(origin) == page
        for n in range(33):
            request(origin, f"/send/{n+2}", f"message=entry-{n:02d}".encode(), status=303)
        page = request(origin)
        assert page.count("<article>") == 64 and "entry-00" not in page and "entry-32" in page
    # Feed the exact bytes to a trusted child, never a command line.
    worker = Path(work) / "worker"
    subprocess.run([cli, "build", source.parents[2] / "docs/tutorial/examples/recover_input.lsyn", worker],
                   check=True, timeout=30)
    with dialog(app, "--worker", worker) as origin:
        request(origin, "/send/0", b"message=echo%2B%26%3C", status=303)
        assert request(origin).count("echo+&amp;&lt;") == 2
    with dialog(app, "--worker", Path(work) / "missing") as origin:
        request(origin, "/send/0", b"message=test", status=303)
        assert "Не удалось получить ответ" in request(origin)

    # A worker that never exits must be stopped on overflow, before its 15 s timeout.
    noisy = Path(work) / "noisy"
    for channel in (1, 2):
        noisy.write_text(f"#!/bin/sh\nwhile :; do printf '%08000d' 1 >&{channel}; done\n")
        noisy.chmod(0o700)
        with dialog(app, "--worker", noisy) as origin:
            request(origin, "/send/0", b"message=test", status=303)
            assert "Вывод обработчика превышает 16 КиБ." in request(origin)
            request(origin, "/clear/1", b"", status=303)
