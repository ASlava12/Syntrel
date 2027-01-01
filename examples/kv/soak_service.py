"""Exercise a single local KV server across many generations and hard restarts."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from pathlib import Path
import argparse
import json
import socket
import subprocess
import tempfile
import time

from check_service import connect, frame, request, serve
from bench_blocks import fixture


def expect(actual, expected):
    if actual != expected:
        raise AssertionError((str(actual)[:300], str(expected)[:300]))


def verify(addr, model):
    with connect(addr) as client:
        keys = sorted(model)
        for start in range(0, len(keys), 64):
            group = keys[start:start + 64]
            expect(request(client, op="get-many", keys=group), {"values": [model[k] for k in group]})
        expect(request(client, op="get", key="unfinished"), {"value": None})


def interrupt_pipeline(peers, addr, epoch):
    # Keep the socket open until the server is killed. Only the first reply
    # is observed, even if the kernel has buffered subsequent replies.
    keys = [f"pending/{epoch}/{i}" for i in range(64)]
    conn, reader = peers.enter_context(connect(addr))
    conn.sendall(b"".join(frame(op="batch", changes=[
        dict(op="put", key=k, value="value/" + k) for k in keys[i:i + 2]
    ]) for i in range(0, len(keys), 2)))
    expect(json.loads(reader.readline()), {"ok": True})
    return keys


def verify_pipeline(addr, keys, model):
    with connect(addr) as client:
        values = request(client, op="get-many", keys=keys)["values"]
    count = sum(value is not None for value in values)
    if count < 2 or count % 2:
        raise AssertionError(f"lost acknowledgement or split batch: {count} keys")
    expected = ["value/" + key for key in keys[:count]] + [None] * (len(keys) - count)
    expect(values, expected)
    model.update(zip(keys, expected))
    return count // 2


def run(app, db, clients, rounds, restarts, interrupt=False):
    # The first confirmed operation rotates. Keep untouched pages in the
    # fixture so every replacement also has to preserve cold values.
    db.write_bytes(fixture(1024))
    model = {f"k{i:05}": "x" * 480 for i in range(1024)}
    model["k00000"] = "512"
    started = time.monotonic()
    extra = 0
    for epoch in range(restarts):
        def writer(worker):
            changes = {}
            with ExitStack() as stack:
                for step in range(rounds):
                    if step % 128 == 0:
                        stack.close()
                        client = stack.enter_context(connect(addr))
                    i = step % 32
                    key = f"{worker}/{i}"
                    mirror = key + "/mirror"
                    value = f"{epoch}:{step}:λ雪\n" + "z" * (step % 173)
                    op = "delete" if step % 97 == 96 and changes.get(key) is not None else "put"
                    batch = [dict(op=op, key=k) for k in (key, mirror)]
                    if op == "put":
                        for row in batch:
                            row["value"] = value
                    expect(request(client, op="batch", changes=batch), {"ok": True})
                    changes[key] = changes[mirror] = value if op == "put" else None
                    if step % 17 == 0:
                        expect(request(client, op="get-many", keys=[mirror, key]),
                               {"values": [changes[key]] * 2})
            return changes

        usage = {}
        with ExitStack() as peers, serve(app, db, usage=usage) as addr:
            with ThreadPoolExecutor(clients) as pool, connect(addr) as observer:
                jobs = [pool.submit(writer, worker) for worker in range(clients)]
                reads = drops = 0
                while not all(job.done() for job in jobs):
                    key = f"{reads % clients}/{(reads // clients) % 32}"
                    response = request(observer, op="get-many", keys=[key, key + "/mirror"])
                    a, b = response["values"]
                    expect(a, b)
                    reads += 1
                    if reads % 32 == 1:
                        # Even a complete JSON object without the terminating LF
                        # must not become a write when the connection disappears.
                        with socket.create_connection(addr, timeout=5) as conn:
                            conn.sendall(frame(op="put", key="unfinished", value="bad")[:-1])
                        drops += 1
                for job in jobs:
                    model.update(job.result())
                # The first batch rotates the prefilled fixture. Every subsequent
                # generation holds 512 rows and folds the next one into the snapshot.
                batches = (epoch + 1) * rounds * clients + extra
                generations, tail = divmod(batches + 512, 513)
                with db.open("rb") as stream:
                    expect(stream.readline(64).split(b":")[-2:], [b"p", f"{generations}\n".encode()])
                verify(addr, model)
            if interrupt:
                pending = interrupt_pipeline(peers, addr, epoch)
        result = subprocess.run([app, db, "check"], capture_output=True, timeout=30)
        repaired = False
        if interrupt and result.returncode == 4 and b"incomplete record" in result.stderr:
            target = db.with_suffix(".recovered")
            subprocess.run([app, db, "recover", target], check=True, stdout=subprocess.PIPE, timeout=30)
            target.replace(db)
            repaired = True
            result = subprocess.run([app, db, "check"], capture_output=True, timeout=30)
        result.check_returncode()
        with serve(app, db) as addr:
            committed = verify_pipeline(addr, pending, model) if interrupt else 0
            verify(addr, model)
        extra += committed
        batches += committed
        generations, tail = divmod(batches + 512, 513)
        with db.open("rb") as stream:
            expect(stream.readline(64).split(b":")[-2:], [b"p", f"{generations}\n".encode()])
        report = result.stdout.decode()
        expect(report.split(",")[0], f"{sum(v is not None for v in model.values())} keys")
        expect(report.split(",")[1], f" {tail} tail records")
        print(json.dumps(dict(epoch=epoch + 1, batches=batches, pipeline_committed=committed,
                              repaired=repaired, verified_keys=len(model), **usage,
                              generation=generations, concurrent_reads=reads, disconnects=drops,
                              elapsed_s=round(time.monotonic() - started, 3))), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("--clients", type=int, default=8)
    parser.add_argument("--rounds", type=int, default=4096)
    parser.add_argument("--restarts", type=int, default=3)
    parser.add_argument("--interrupt", action="store_true",
                        help="kill after reading one reply from 32 additional batches per epoch")
    args = parser.parse_args()
    if min(args.clients, args.rounds, args.restarts) < 1:
        parser.error("counts must be positive")
    with tempfile.TemporaryDirectory() as work:
        run(args.app.resolve(), Path(work) / "database", args.clients, args.rounds, args.restarts, args.interrupt)
