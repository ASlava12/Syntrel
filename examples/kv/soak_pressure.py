"""Hold back KV commits while checking reads, cancelled frames and recovery."""
import argparse
from contextlib import ExitStack, contextmanager
import fcntl
import json
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile
import time

from bench_blocks import fixture
from check_service import connect, frame, request, serve
from soak_service import expect, verify

WRITERS = 16
KEYS = [f"pair/{i}/{side}" for i in range(WRITERS) for side in range(2)]


@contextmanager
def lock(db):
    with db.open("rb") as held:
        fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield


def enqueue(addr, peers, observer, model, step, hold_ms):
    changes = {key: f"{step}/{key}/雪" for key in KEYS}
    for i, (conn, _) in enumerate(peers):
        pair = KEYS[2 * i:2 * i + 2]
        conn.sendall(frame(op="batch", changes=[dict(op="put", key=k, value=changes[k]) for k in pair])
                     + frame(op="get-many", keys=pair))

    # A complete JSON object without the final LF must never be published.
    with socket.create_connection(addr, timeout=3) as client:
        client.sendall(frame(op="put", key="unfinished", value=str(step))[:-1])
        client.shutdown(socket.SHUT_WR)
        expect(client.recv(1), b"")

    old = {"values": [model.get(k) for k in KEYS]}
    expect(request(observer, op="get-many", keys=KEYS), old)
    writers = [c for c, _ in peers]
    if select.select(writers, [], [], hold_ms / 1000)[0]:
        raise AssertionError(f"round {step}: response while journal locked")
    expect(request(observer, op="get-many", keys=KEYS), old)
    expect(request(observer, op="get", key="unfinished"), {"value": None})
    if select.select(writers, [], [], 0)[0]:
        raise AssertionError(f"round {step}: response before unlock")
    return changes


def run(app, db, rounds, hold_ms):
    db.write_bytes(fixture(1024))
    model = {f"k{i:05}": "x" * 480 for i in range(1024)}
    model["k00000"] = "512"
    started = time.monotonic()
    usage, samples = {}, []
    # Keep both the final lock and the peers alive through SIGKILL.
    with ExitStack() as stack, serve(app, db, usage=usage, with_pid=True) as (addr, pid):
        peers = [stack.enter_context(connect(addr)) for _ in range(WRITERS)]
        observer = stack.enter_context(connect(addr))
        for step in range(1, rounds + 1):
            # Rotation can replace the inode, so take a fresh lock every round.
            with lock(db):
                changes = enqueue(addr, peers, observer, model, step, hold_ms)
            for i, (_, reader) in enumerate(peers):
                expect(json.loads(reader.readline()), {"ok": True})
                pair = KEYS[2 * i:2 * i + 2]
                expect(json.loads(reader.readline()), {"values": [changes[k] for k in pair]})
            model.update(changes)
            expect(request(observer, op="get-many", keys=KEYS), {"values": list(changes.values())})
            if step == 1 or step % min(120, max(1, rounds // 10)) == 0 or step == rounds:
                rss = subprocess.check_output(["ps", "-o", "rss=", "-p", str(pid)], timeout=3)
                sample = dict(round=step, rss_kib=int(rss), elapsed_s=round(time.monotonic() - started, 3))
                samples.append(sample)
                if rounds > 120:
                    print(json.dumps(sample), file=sys.stderr, flush=True)
        verify(addr, model)
        stack.enter_context(lock(db))
        enqueue(addr, peers, observer, model, rounds + 1, hold_ms)

    batches = rounds * WRITERS
    generation, tail = divmod(batches + 512, 513)
    report = subprocess.check_output([app, db, "check"], timeout=30).decode()
    expect(report.split(",")[:2], [f"{len(model)} keys", f" {tail} tail records"])
    with db.open("rb") as stream:
        expect(stream.readline(64).split(b":")[-2:], [b"p", f"{generation}\n".encode()])
    with serve(app, db) as addr:
        verify(addr, model)
    return dict(rounds=rounds, writers=WRITERS, hold_ms=hold_ms, confirmed_batches=batches,
                interrupted_batches=WRITERS, incomplete_frames=rounds + 1, generation=generation,
                tail=tail, verified_keys=len(model), samples=samples, **usage,
                elapsed_s=round(time.monotonic() - started, 3))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("--rounds", type=int, default=128)
    parser.add_argument("--hold-ms", type=int, default=50)
    args = parser.parse_args()
    if args.rounds < 1 or not 1 <= args.hold_ms < 10000:
        parser.error("use positive rounds and a hold below the 10-second peer timeout")
    with tempfile.TemporaryDirectory() as work:
        print(json.dumps(run(args.app.resolve(), Path(work) / "database", args.rounds, args.hold_ms)))
