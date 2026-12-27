"""Loopback HTTP/1.1 including the client. New connection per request by default."""
import argparse
import json
import random
import resource
from contextlib import ExitStack
from pathlib import Path
import select
import socket
import statistics
import subprocess
import tempfile
import time

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("cli", type=Path)
parser.add_argument("--adapter", action="store_true", help="also measure the Go transport with the same worker")
parser.add_argument("--keep-alive", type=int, metavar="N",
                    help="send batches over N persistent connections with one outstanding request each")
parser.add_argument("--idle", type=int, default=0,
                    help="additional established, idle keep-alive connections per series")
parser.add_argument("--baseline", type=Path, help="another compiled worker to run alongside the current build")
parser.add_argument("--body-bytes", type=int, help="size of static ASCII route content before the banner")
parser.add_argument("--routes", type=int, help="exercise every route in shuffled order on persistent connections")
args = parser.parse_args()
if args.routes is not None and (args.routes < 1 or not args.keep_alive or args.body_bytes is not None):
    parser.error("--routes requires a positive count and --keep-alive, without --body-bytes")
if args.body_bytes is not None and args.body_bytes < 0:
    parser.error("body size must be nonnegative")
content = "Syntrel" if args.body_bytes is None else "x" * args.body_bytes
expected = b"Hello, " + content.encode()
if args.idle < 0 or (args.idle and not args.keep_alive):
    parser.error("--idle needs --keep-alive and a nonnegative count")
if args.keep_alive is not None and args.keep_alive < 1:
    parser.error("connection count must be positive")
if args.keep_alive:
    soft, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft != resource.RLIM_INFINITY and args.keep_alive + args.idle + 3 > soft:
        parser.error(f"the client needs more than the current soft limit of {soft} descriptors")
request = b"GET / HTTP/1.1\r\nHost: alpha.test\r\nConnection: close\r\n\r\n"


def check_response(stream, body=expected):
    if not stream.readline().startswith(b"HTTP/1.1 200 "):
        raise ValueError("unexpected status or closed keep-alive connection")
    length = None
    while (line := stream.readline()) != b"\r\n":
        if not line:
            raise ValueError("truncated headers")
        if line.lower().startswith(b"content-length:"):
            length = int(line.partition(b":")[2])
    if length != len(body) or stream.read(length) != body:
        raise ValueError("invalid response")


def persistent(port, count, peers):
    message = b"GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n"
    requests = [(message, expected)]
    if args.routes:
        requests = [(f"GET /r{i:08} HTTP/1.1\r\nHost: alpha.test\r\n\r\n".encode(),
                     f"Hello, {i}".encode()) for i in range(args.routes)]
        random.Random(528).shuffle(requests)
    with ExitStack() as stack:
        connections = [stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=5))
                       for _ in range(peers)]
        streams = [stack.enter_context(conn.makefile("rb")) for conn in connections]
        idle = []
        for _ in range(args.idle):
            conn = stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=5))
            idle.append(conn)
            conn.sendall(requests[0][0])
            with conn.makefile("rb") as stream:
                check_response(stream, requests[0][1])
        rounds = (count + peers - 1) // peers
        batches = [[requests[(i * peers + j) % len(requests)] for j in range(peers)] for i in range(rounds)]
        start = time.perf_counter()
        for batch in batches:
            for conn, (wire, _) in zip(connections, batch):
                conn.sendall(wire)
            for stream, (_, body) in zip(streams, batch):
                check_response(stream, body)
        duration = time.perf_counter() - start
        # A timed-out connection would make the idle count misleading.
        probe = select.poll()
        for conn in idle:
            probe.register(conn, select.POLLIN)
        if idle and probe.poll(0):
            raise RuntimeError("idle connections closed during measurement")
        return rounds * peers / duration


def sample(port, count):
    if args.keep_alive:
        return persistent(port, count, args.keep_alive)
    start = time.perf_counter()
    for _ in range(count):
        with socket.socket() as client:
            client.settimeout(5)
            client.connect(("127.0.0.1", port))
            client.sendall(request)
            raw = bytearray()
            while chunk := client.recv(4096):
                raw.extend(chunk)
            header, _, body = raw.partition(b"\r\n\r\n")
            if not header.startswith(b"HTTP/1.1 200 ") or body != expected:
                raise ValueError(raw)
    return count / (time.perf_counter() - start)


def stop(server):
    if server.poll() is None:
        server.terminate()
    server.wait(timeout=10)


with tempfile.TemporaryDirectory() as work, ExitStack() as stack:
    worker = Path(work) / "worker"
    subprocess.run([args.cli.resolve(), "build", root / "src/worker.lsyn", worker], check=True)
    manifest = "sites.json"
    if args.routes:
        manifest = Path(work) / "sites.json"
        routes = [{"path": f"/r{i:08}", "body": str(i)} for i in range(args.routes)]
        random.Random(527).shuffle(routes)
        manifest.write_text(json.dumps([{"host": "alpha.test", "owner": "alice", "routes": routes}]))
    elif args.body_bytes is not None:
        manifest = Path(work) / "sites.json"
        manifest.write_text(json.dumps([{"host": "alpha.test", "owner": "alice",
                                         "routes": [{"path": "/", "body": content}]}]))
    commands = {"native": [worker, "--http-local", manifest]}
    if args.baseline:
        commands["baseline"] = [args.baseline.resolve(), "--http-local", manifest]
    if args.adapter:
        adapter = Path(work) / "adapter"
        subprocess.run(["go", "build", "-o", adapter, "http/main.go", "http/delivery.go",
                        "http/challenge.go"], cwd=root, check=True)
        commands["adapter"] = [adapter, worker, manifest]
    ports = {}
    rates = {name: [] for name in commands}
    for name, command in commands.items():
        server = subprocess.Popen(command, cwd=root, stdout=subprocess.PIPE)
        stack.callback(stop, server)
        if not select.select([server.stdout], [], [], 20)[0]:
            raise TimeoutError(name)
        line = server.stdout.readline().decode().strip().removeprefix("ready ")
        if not line.startswith("127.0.0.1:"):
            raise ValueError(line)
        ports[name] = int(line.split(":")[1])
        sample(ports[name], 50)
    for i in range(5):
        for name in (reversed(ports) if i % 2 else ports):
            rates[name].append(sample(ports[name], max(500, args.routes or 0)))
    for name, series in rates.items():
        print(name, "requests/s", *map(round, series), "median", round(statistics.median(series)))
