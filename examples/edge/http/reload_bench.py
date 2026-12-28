"""Measure request delays during an atomic replacement of a local HTTP snapshot."""
import argparse
import http.client
import json
import random
from pathlib import Path
import select
import shutil
import statistics
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("cli", type=Path, help="syntrel compiler")
parser.add_argument("--sites", type=int, default=2000)
parser.add_argument("--runs", type=int, default=5)
parser.add_argument("--routes", type=int, default=1, help="routes per domain")
parser.add_argument("--extra-bytes", type=int, default=0,
                    help="add one static body of this size to the first site")
parser.add_argument("--external", action="store_true", help="use separate route files")
parser.add_argument("--baseline", type=Path, help="compare with an existing compiled worker")
parser.add_argument("--order", choices=("sorted", "reverse", "random"), default="sorted")
args = parser.parse_args()
if min(args.sites, args.runs, args.routes) < 1:
    parser.error("counts must be positive")


if args.extra_bytes < 0:
    parser.error("extra bytes must be nonnegative")


def site(index, version):
    return {"host": f"a{index:08}.test", "owner": "operator",
            "routes": [{"path": "/", "body": str(version)}]}


def trial(work, worker):
    live = work / "live.json"
    live.write_text(json.dumps([site(0, 0)]))
    candidate = work / "next.json"
    entries = [site(i, 1) for i in range(args.sites)]
    if args.extra_bytes:
        entries[0]["routes"].append({"path": "/large", "body": "a" * args.extra_bytes})
    for i, entry in enumerate(entries):
        entry["routes"].extend({"path": f"/r{j:08}", "body": str(j)} for j in range(1, args.routes))
        if args.order == "reverse":
            entry["routes"].reverse()
        elif args.order == "random":
            random.Random(527 + i).shuffle(entry["routes"])
        if args.external:
            path = work / f"routes{i}.json"
            path.write_text(json.dumps(entry.pop("routes")))
            entry["file"] = str(path)
    if args.order == "reverse":
        entries.reverse()
    elif args.order == "random":
        random.Random(527).shuffle(entries)
    candidate.write_text(json.dumps(entries))
    server = subprocess.Popen([worker, "--http-local", live], stdout=subprocess.PIPE)
    try:
        if not select.select([server.stdout], [], [], 10)[0]:
            raise TimeoutError("startup")
        client = http.client.HTTPConnection(server.stdout.readline().decode().strip(), timeout=20)
        try:
            def fetch(path="/", host="a00000000.test"):
                client.request("GET", path, headers={"Host": host})
                response = client.getresponse()
                assert response.status == 200
                return response.read()
            assert fetch() == b"Hello, 0"
            before = client.sock
            start = time.monotonic()
            candidate.replace(live)
            samples = []
            while True:
                begin = time.monotonic()
                body = fetch()
                end = time.monotonic()
                samples.append(1000 * (end - begin))
                if body == b"Hello, 1":
                    break
                assert body == b"Hello, 0"
                if end - start > 20:
                    raise TimeoutError("replacement")
            assert before is client.sock and fetch() == b"Hello, 1"
            if args.extra_bytes:
                assert fetch("/large") == b"Hello, " + b"a" * args.extra_bytes
            if args.sites > 1:
                assert fetch(host=f"a{args.sites-1:08}.test") == b"Hello, 1"
            if args.routes > 1:
                last = args.routes - 1
                assert fetch(f"/r{last:08}") == f"Hello, {last}".encode()
            assert select.select([server.stdout], [], [], 5)[0]
            assert server.stdout.readline() == b"reloaded\n"
            return len(samples), 1000 * (end - start), max(samples)
        finally:
            client.close()
    finally:
        if server.poll() is None:
            server.terminate()
        server.wait(timeout=10)


with tempfile.TemporaryDirectory() as temp:
    work = Path(temp)
    tree = work / "src"
    shutil.copytree(Path(__file__).resolve().parents[1] / "src", tree)
    source = tree / "worker.lsyn"
    normal = work / "normal"
    control = work / "control"
    subprocess.run([args.cli.resolve(), "build", "-O2", source, normal], check=True)
    if args.baseline:
        shutil.copyfile(args.baseline, control)
        control.chmod(0o700)
    else:
        # Same parser and HTTP path. Omit the between-grant and route polls.
        loader = tree / "reload.lsyn"
        code = loader.read_text()
        start = code.index("    match server.wait_for(0)?:", code.index("function yield_route["))
        end = code.index("    return Ok(())", start)
        loader.write_text(code[:start] + code[end:])
        subprocess.run([args.cli.resolve(), "build", "-O2", source, control], check=True)
    print("mode,requests,activation_ms,max_request_ms")
    results = {normal: [], control: []}
    for i in range(args.runs):
        for worker in (reversed(results) if i % 2 else results):
            row = trial(work, worker)
            results[worker].append(row)
            print("%s,%d,%.3f,%.3f" % (worker.name, *row), flush=True)
    for worker, rows in results.items():
        print(worker.name, "medians", *(round(statistics.median(col), 3) for col in zip(*rows)))
