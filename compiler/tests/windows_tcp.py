"""Cross-build on the SDK host, then exercise loopback on Windows or Wine."""
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading


def build(cli, target, root):
    root.mkdir(parents=True, exist_ok=True)
    for name in ("echo", "events", "tasks", "file"):
        source = Path(__file__).with_name("fixtures") / ("tcp_" + name + ".lsyn")
        subprocess.run([cli, "build", "--target", target, source, root / (name + ".exe")], check=True)
    worker = Path(__file__).resolve().parents[2] / "examples/edge/src/worker.lsyn"
    subprocess.run([cli, "build", "--target", target, worker, root / "edge.exe"], check=True)


def receive(client):
    data = bytearray()
    while chunk := client.recv(65536):
        data.extend(chunk)
    return data


def echo(address):
    for sample in (bytes(range(256)) * 300, b""):
        with socket.create_connection(address, timeout=30) as client:
            client.sendall(sample)
            client.shutdown(socket.SHUT_WR)
            assert receive(client) == sample + b"done"


def events(address):
    with socket.create_connection(address, timeout=30) as idle, socket.socket() as large:
        large.settimeout(30)
        large.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
        large.connect(address)
        large.sendall(b"w")
        with socket.create_connection(address, timeout=30) as quick:
            quick.sendall(b"r")
            assert quick.recv(1) == b"a"
            quick.sendall(b"s")
            assert quick.recv(1) == b"b" and quick.recv(1) == b"c"
            quick.sendall(b"t")
            assert receive(quick) == b"ready"
        assert receive(large) == b"abc12345" * (1 << 18) + b"suffixend"
        assert idle.recv(1) == b""


def edge(command, work):
    manifest = work / "sites.json"
    sites = b'[{"host":"alpha.test","owner":"alice","file":"site.json"}]'
    manifest.write_bytes(sites)
    site = work / "site.json"
    site.write_bytes(b'[{"path":"/","body":"first"}]')
    with subprocess.Popen([*command, "--http-local", "sites.json"], cwd=work,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
        timer = threading.Timer(90, p.kill)
        timer.start()
        try:
            line = p.stdout.readline()
            assert line.startswith(b"127.0.0.1:"), (line, p.communicate(timeout=10))
            port = int(line.split(b":")[1])

            def request(body):
                with socket.create_connection(("127.0.0.1", port), timeout=15) as client:
                    client.sendall(b"GET / HTTP/1.1\r\nHost: alpha.test\r\nConnection: close\r\n\r\n")
                    response = receive(client)
                    assert response.startswith(b"HTTP/1.1 200 ") and response.split(b"\r\n\r\n", 1)[1] == body, response

            def publish(data, expected):
                tmp = work / "next.json"
                tmp.write_bytes(data)
                tmp.replace(manifest)
                event = p.stdout.readline().strip()
                assert event == expected, event

            request(b"Hello, first")
            publish(b"[", b"rejected")
            request(b"Hello, first")
            site.write_bytes(b'[{"path":"/","body":"second"}]')
            publish(sites, b"reloaded")
            request(b"Hello, second")
        finally:
            timer.cancel()
            if p.poll() is None:
                p.kill()
    print("Edge HTTP and config reload OK", flush=True)


def run(root, runner, work):
    (work / "empty").touch()
    (work / "payload").write_bytes(b"abcd" * 8192)
    for name, exercise in (("tasks", None), ("file", None), ("echo", echo), ("events", events)):
        command = [*runner, root / (name + ".exe")]
        with subprocess.Popen(command, cwd=work, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
            # Windows select() cannot monitor the stdout pipe.
            timer = threading.Timer(90, p.kill)
            timer.start()
            try:
                if exercise:
                    port = p.stdout.readline()
                    assert port, (command, p.communicate(timeout=10))
                    exercise(("127.0.0.1", int(port)))
                out, err = p.communicate(timeout=90)
                assert (p.returncode, out, err) == (0, b"", b""), (command, p.returncode, out, err)
            finally:
                timer.cancel()
                if p.poll() is None:
                    p.kill()
        print(name, "OK", flush=True)
    edge([*runner, root / "edge.exe"], work)


if __name__ == "__main__":
    if len(sys.argv) == 5 and sys.argv[1] == "build":
        build(sys.argv[2], sys.argv[3], Path(sys.argv[4]).resolve())
    elif len(sys.argv) >= 3 and sys.argv[1] == "run":
        with tempfile.TemporaryDirectory() as tmp:
            run(Path(sys.argv[2]).resolve(), sys.argv[3:], Path(tmp))
    else:
        sys.exit("windows_tcp.py build <syntrel> <windows-ARCH> <dir> | run <dir> [wine]")
