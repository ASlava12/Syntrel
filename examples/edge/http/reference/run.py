"""Loopback HTTP/1.1 comparison. Omit nginx and caddy with --baseline to compare two Edge builds."""
import argparse
import json
import os
from pathlib import Path
import select
import socket
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("edge", type=Path)
parser.add_argument("nginx", type=Path, nargs="?")
parser.add_argument("caddy", type=Path, nargs="?")
parser.add_argument("client", type=Path)
parser.add_argument("--rounds", default=3, type=int)
parser.add_argument("--duration", default="2s")
parser.add_argument("--baseline", type=Path, help="previous Edge executable to include in each round")
parser.add_argument("--headers", action="store_true", help="send six HTTP headers instead of Host alone")
args = parser.parse_args()
paired = args.nginx is None
if (args.nginx is None) != (args.caddy is None) or (paired and not args.baseline):
    parser.error("supply both nginx and caddy or use --baseline with only edge and client")
if args.rounds < 1:
    parser.error("--rounds must be positive")


def measure(directory, name, size, peers):
    env = dict(os.environ, HOME=str(directory), XDG_CONFIG_HOME=str(directory),
               XDG_DATA_HOME=str(directory))
    env.pop("GOMAXPROCS", None)
    if name == "caddy1":
        env["GOMAXPROCS"] = "1"
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    addr = f"127.0.0.1:{port}"
    body = "Hello, " + "x" * (size - 7)
    (directory / "body").write_text(body)
    if name in ("edge", "baseline"):
        sites = [{"host": "alpha.test", "owner": "operator", "routes": [{"path": "/", "body": body[7:]}]}]
        (directory / "sites.json").write_text(json.dumps(sites))
        executable = args.baseline if name == "baseline" else args.edge
        cmd = [executable.resolve(), "--http-local", "sites.json"]
    elif name == "nginx":
        (directory / "logs").mkdir(exist_ok=True)
        (directory / "nginx.conf").write_text(f"""
daemon off;
master_process off;
worker_processes 1;
error_log stderr warn;
events {{ worker_connections 1024; }}
http {{
    access_log off;
    keepalive_requests 10000000;
    server {{ listen {addr} default_server; server_name _; return 421; }}
    server {{ listen {addr}; server_name alpha.test; location = / {{ return 200 "{body}"; }} }}
}}
""")
        cmd = [args.nginx.resolve(), "-p", str(directory) + "/", "-c", "nginx.conf"]
    else:
        route = {"match": [{"host": ["alpha.test"], "path": ["/"]}],
                 "handle": [{"handler": "static_response", "body": body,
                             "headers": {"Content-Type": ["text/plain; charset=utf-8"]}}]}
        server = {"listen": [addr], "automatic_https": {"disable": True},
                  "protocols": ["h1"], "routes": [route]}
        config = {"admin": {"disabled": True}, "apps": {"http": {"servers": {"test": server}}}}
        (directory / "config.json").write_text(json.dumps(config))
        cmd = [args.caddy.resolve(), "run", "--config", "config.json"]
    with subprocess.Popen(cmd, cwd=directory, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as proc:
        try:
            if name in ("edge", "baseline"):
                assert select.select([proc.stdout], [], [], 10)[0]
                port = int(proc.stdout.readline().split(b":")[1])
            else:
                deadline = time.monotonic() + 10
                while True:
                    if proc.poll() is not None:
                        raise RuntimeError(proc.stderr.read())
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=1):
                            break
                    except ConnectionRefusedError:
                        if time.monotonic() > deadline:
                            raise TimeoutError(name)
                        time.sleep(.02)
            result = subprocess.check_output([args.client.resolve(), str(port), str(peers),
                                              directory / "body", args.duration] + (["headers"] if args.headers else []),
                                             timeout=60, text=True)
            return result.strip()
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=10)


print("round,body_bytes,connections,server,requests,requests_per_s,p50_ms,p99_ms", flush=True)
profiles = [(14, 32)] if paired else [(14, 1), (14, 32), (2048, 32)]
names = ["baseline", "edge"] if paired else ["edge", "nginx", "caddy1", "caddy"]
if args.baseline and not paired:
    names.append("baseline")
for size, peers in profiles:
    for i in range(args.rounds):
        for name in names[i % len(names):] + names[:i % len(names)]:
            with tempfile.TemporaryDirectory() as work:
                row = measure(Path(work), name, size, peers)
                print(i + 1, size, peers, name, row, sep=",", flush=True)
