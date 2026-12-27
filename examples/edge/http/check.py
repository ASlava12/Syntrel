"""Loopback integration test with optional local Pebble orders."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from http.client import HTTPConnection, HTTPSConnection
import json
from pathlib import Path
import select
import signal
import socket
import ssl
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser()
parser.add_argument("cli", type=Path)
parser.add_argument("--nodes", type=int, default=3)
parser.add_argument("--race", action="store_true")
parser.add_argument("--pebble-dir", type=Path)
parser.add_argument("--fresh", action="store_true", help="require HTTP-01 again on renewal")
args = parser.parse_args()
if not __debug__:
    parser.error("integration checks require Python assertions")
if args.nodes < 2:
    parser.error("at least two nodes are needed for a partial rollout")
if args.fresh and not args.pebble_dir:
    parser.error("--fresh requires --pebble-dir")


def message(proc):
    assert select.select([proc.stdout], [], [], 20)[0], "worker startup or reload timeout"
    line = proc.stdout.readline().strip()
    assert line, proc.poll()
    return line


def atomic(path, value):
    temp = path.with_suffix(".next")
    temp.write_text(json.dumps(value))
    temp.replace(path)


def identity(base, name, usage):
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec",
                    "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "1",
                    "-subj", f"/CN={name}", "-addext", "subjectAltName=IP:127.0.0.1",
                    "-addext", "basicConstraints=critical,CA:FALSE", "-addext", f"extendedKeyUsage={usage}",
                    "-keyout", base.with_suffix(".key"), "-out", base.with_suffix(".pem")],
                   check=True, capture_output=True, timeout=15)


class Node:
    def __init__(self, path, stack):
        path.mkdir()
        self.path = path
        for name in ("sites.json", "site.json", "beta.json"):
            (path / name).write_bytes((root / name).read_bytes())
        atomic(path / "certs.json", [])
        self.name = "node-" + path.name
        self.command = [gateway, worker, "sites.json", "certs.json"]
        if args.pebble_dir:
            identity(path / "node", self.name, "serverAuth")
            (path / "coordinator.pem").write_bytes((directory / "coordinator.pem").read_bytes())
            self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            self.context.load_verify_locations(cafile=str(path / "node.pem"))
            self.context.load_cert_chain(directory / "coordinator.pem", directory / "coordinator.key")
            atomic(path / "control.json", {"node": self.name, "allowed": ["alpha.test"], "policy": str(policy)})
            self.command.append("control.json")
        stack.callback(self.close)
        self.start()

    def start(self):
        self.proc = subprocess.Popen(self.command, cwd=self.path, text=True, stdout=subprocess.PIPE)
        status, self.address, self.secure, *private = message(self.proc).split()
        assert status == "ready" and self.address.startswith("127.0.0.1:")
        if args.pebble_dir:
            self.control, = private

    def send(self, payload, context=None, endpoint="/certificate"):
        conn = HTTPSConnection(self.control, context=context or self.context, timeout=15)
        try:
            conn.request("PUT", endpoint, body=json.dumps(payload).encode(),
                         headers={"Content-Type": "application/json"})
            res = conn.getresponse()
            assert res.read() == b""
            return res.status
        finally:
            conn.close()

    def close(self):
        self.proc.terminate()
        try:
            assert self.proc.wait(timeout=30) == 0
        finally:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()
            self.proc.stdout.close()

    def reload(self, expected="reloaded"):
        self.proc.send_signal(signal.SIGHUP)
        assert message(self.proc) == expected

    def https(self, context, expected, authority="alpha.test"):
        ip, port = self.secure.split(":")
        conn = HTTPConnection(self.secure, timeout=10)
        try:
            with socket.create_connection((ip, int(port)), timeout=10) as raw:
                conn.sock = context.wrap_socket(raw, server_hostname="alpha.test")
                assert conn.sock.getpeercert(binary_form=True) == expected
                conn.request("GET", "/", headers={"Host": authority})
                response = conn.getresponse()
                return response.status, response.read().decode()
        finally:
            conn.close()

    def request(self, host, path="/", method="GET"):
        conn = HTTPConnection(self.address, timeout=15)
        try:
            conn.request(method, path, headers={"Host": host})
            res = conn.getresponse()
            body = res.read()
            if res.status == 200:
                assert int(res.getheader("Content-Length")) == (len(body) if method != "HEAD" else 14)
            return res.status, body.decode()
        finally:
            conn.close()


with tempfile.TemporaryDirectory() as work, ExitStack() as stack:
    directory = Path(work)
    worker, gateway = directory / "worker", directory / "gateway"
    subprocess.run([args.cli.resolve(), "build", root / "src/worker.lsyn", worker], check=True)
    subprocess.run(["go", "build", *(["-race"] if args.race else []),
                    "-o", gateway, root / "http/main.go", root / "http/delivery.go", root / "http/challenge.go"], check=True)
    if args.pebble_dir:
        policy = directory / "receive"
        subprocess.run([args.cli.resolve(), "build", root / "src/receive.lsyn", policy], check=True)
        identity(directory / "coordinator", "coordinator", "clientAuth")
    nodes = [Node(directory / str(i), stack) for i in range(args.nodes)]
    def validate():
        return subprocess.run([worker, "--check", "sites.json"], cwd=nodes[0].path,
                              capture_output=True, timeout=10)
    valid = validate()
    assert valid.returncode == 0 and json.loads(valid.stdout) == "OK: 2 sites", valid
    host = "alpha.test"
    proof = {"token": "test-token", "answer": "test-token.synthetic"}
    challenge = "/.well-known/acme-challenge/" + proof["token"]
    manifest = json.loads((root / "sites.json").read_text())
    manifest[0]["proof"] = proof

    def ready():
        return all(node.request(host, challenge) == (200, proof["answer"]) for node in nodes)

    for node in nodes:
        assert node.request("ALPHA.test:80", "/?x=1") == (200, "Hello, Syntrel")
        assert node.request(host, "/", "HEAD") == (200, "")
        assert node.request(host, "/", "POST")[0] == 405
        assert node.request("beta.test") == (200, "Hello, Beta")
        assert node.request("other.test")[0] == 421
        assert node.request(host, "/missing")[0] == 404
        assert node.request(host, challenge)[0] == 404
        if not args.pebble_dir:
            atomic(node.path / "sites.json", manifest)
    if not args.pebble_dir:
        for node in nodes[:-1]:
            node.reload()
        assert not ready()
        nodes[-1].reload()
        assert ready()
        for node in nodes:
            assert node.request("beta.test", challenge)[0] == 404
            assert node.request(host, challenge + "x")[0] == 404
    first = nodes[0]
    atomic(first.path / "site.json", [{"path": "/", "body": "changed", "typo": 1}])
    invalid = validate()
    offset = (first.path / "site.json").read_bytes().index(b'"typo"')
    assert invalid.returncode == 4 and json.loads(invalid.stdout) == f"site.json at byte {offset}: unknown field typo", invalid
    first.reload("rejected")
    assert first.request(host) == (200, "Hello, Syntrel")
    atomic(first.path / "site.json", [{"path": challenge, "body": "tenant"}])
    first.reload("rejected")
    assert (args.pebble_dir or ready()) and first.request(host) == (200, "Hello, Syntrel")
    atomic(first.path / "site.json", [{"path": "/", "body": "雪\nnew"}])
    with ThreadPoolExecutor(max_workers=8) as pool:
        calls = [pool.submit(first.request, host) for _ in range(120)]
        first.reload()
        for call in calls:
            assert call.result() in [(200, "Hello, Syntrel"), (200, "Hello, 雪\nnew")]
    assert first.request(host) == (200, "Hello, 雪\nnew")
    assert first.request("beta.test") == (200, "Hello, Beta")
    if args.pebble_dir:
        from pebble_check import run
        run(root, args.cli.resolve(), args.pebble_dir.resolve(), directory, nodes, message, not args.fresh)
        raise SystemExit(0)

    # Offline substitute for two successive deliveries by one operator.
    # Trust is local to this test client. No public ACME or system trust changes.
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    certs = []
    for version in (1, 2):
        key = directory / f"key{version}.pem"
        chain = directory / f"chain{version}.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "ec",
                        "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "1",
                        "-subj", f"/CN=local-test-{version}", "-addext", "subjectAltName=DNS:alpha.test",
                        "-keyout", key, "-out", chain], check=True, capture_output=True, timeout=15)
        context.load_verify_locations(cafile=str(chain))
        certs.append(ssl.PEM_cert_to_DER_cert(chain.read_text()))
        for node in nodes:
            for file in (chain, key):
                (node.path / file.name).write_bytes(file.read_bytes())
                (node.path / file.name).chmod(0o600)
            entry = {"host": host, "chain": chain.name, "key": key.name}
            if version == 2:
                atomic(node.path / "certs.json", [dict(entry, key="key1.pem")])
                node.reload("rejected")
                assert node.https(context, certs[0])[0] == 200
            atomic(node.path / "certs.json", [entry])
            node.reload()
            assert node.https(context, certs[-1], "beta.test")[0] == 421
        for node in nodes:
            assert node.https(context, certs[-1]) == (200, "Hello, 雪\nnew" if node is first else "Hello, Syntrel")
    assert certs[0] != certs[1]
    del manifest[0]["proof"]
    for node in nodes:
        atomic(node.path / "sites.json", manifest)
        node.reload()
        assert node.request(host, challenge)[0] == 404
        assert node.https(context, certs[-1])[0] == 200
    print(len(nodes), "nodes passed HTTP, reload, challenge readiness, TLS rotation and cleanup")
