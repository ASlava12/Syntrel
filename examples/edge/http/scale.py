"""Measure cold startup and full-to-full replacement on a compiled Edge worker."""
import argparse
import http.client
import json
import os
from pathlib import Path
import random
import select
import statistics
import subprocess
import sys
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("worker", type=Path)
parser.add_argument("--sites", type=int, default=20000)
parser.add_argument("--routes", type=int, default=10)
parser.add_argument("--runs", type=int, default=3)
args = parser.parse_args()
if min(args.sites, args.routes, args.runs) < 1:
    parser.error("counts must be positive")
if sys.platform not in ("darwin", "linux"):
    parser.error("RSS measurement requires macOS or Linux")


def snapshot(path, version):
    rng = random.Random(528 + version)
    sites = list(range(args.sites))
    rng.shuffle(sites)
    with path.open("w") as out:
        out.write("[")
        for idx, site in enumerate(sites):
            if idx:
                out.write(",")
            routes = [{"path": f"/r{i}", "body": f"{version}/{site}/{i}"} for i in range(args.routes)]
            rng.shuffle(routes)
            json.dump({"host": f"a{site}.test", "owner": f"user{site}", "routes": routes},
                      out, separators=(",", ":"))
        out.write("]")


def measure(work):
    live = work / "live.json"
    candidate = work / "candidate.json"
    snapshot(live, 0)
    snapshot(candidate, 1)
    start = time.perf_counter()
    with subprocess.Popen([args.worker.resolve(), "--http-local", live], stdout=subprocess.PIPE,
                          bufsize=0) as child:
        try:
            def notice():
                if not select.select([child.stdout], [], [], 180)[0]:
                    raise TimeoutError("no announcement")
                result = child.stdout.readline().decode().strip()
                if not result:
                    raise RuntimeError(f"server exited with {child.wait()}")
                return result
            address = notice()
            ready = time.perf_counter() - start
            client = http.client.HTTPConnection(address, timeout=30)
            try:
                def fetch(site, route):
                    client.request("GET", f"/r{route}", headers={"Host": f"a{site}.test"})
                    response = client.getresponse()
                    assert response.status == 200
                    return response.read()
                def verify(version):
                    for site in {0, args.sites // 2, args.sites - 1}:
                        for route in {0, args.routes // 2, args.routes - 1}:
                            assert fetch(site, route) == f"Hello, {version}/{site}/{route}".encode()
                verify(0)
                connection = client.sock
                delays = []
                started = time.perf_counter()
                candidate.replace(live)
                while True:
                    before = time.perf_counter()
                    body = fetch(0, 0)
                    end = time.perf_counter()
                    delays.append((end - before) * 1000)
                    if body == b"Hello, 1/0/0":
                        break
                    assert body == b"Hello, 0/0/0"
                    if end - started > 180:
                        raise TimeoutError("old generation still active")
                assert notice() == "reloaded"
                verify(1)
                assert connection is not None and client.sock is connection
                if sys.platform == "linux":
                    status = Path(f"/proc/{child.pid}/status").read_text().splitlines()
                    peak = int(next(line.split()[1] for line in status if line.startswith("VmHWM:"))) / 1024
            finally:
                client.close()
        finally:
            if child.poll() is None:
                child.terminate()
                _, status, usage = os.wait4(child.pid, 0)
                child.returncode = os.waitstatus_to_exitcode(status)
                if sys.platform == "darwin":
                    peak = usage.ru_maxrss / 1024**2
    return (args.sites, args.sites * args.routes, live.stat().st_size, round(ready, 3),
            round(end - started, 3), len(delays), round(statistics.quantiles(delays, n=100)[98], 3),
            round(max(delays), 3), round(peak, 3))


with tempfile.TemporaryDirectory() as work:
    print("sites,routes,json_bytes,start_s,reload_s,requests,p99_ms,max_ms,peak_mib", flush=True)
    for _ in range(args.runs):
        print(*measure(Path(work)), sep=",", flush=True)
