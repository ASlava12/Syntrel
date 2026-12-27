"""Compare one process per get with warmed persistent loopback connections."""
import concurrent.futures
import csv
import json
import multiprocessing
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import threading
import time

from bench_blocks import fixture
from check_service import serve, connect, frame

clock = time.perf_counter_ns


def setup(barrier):
    global ready
    ready = barrier


def run(addr, worker):
    timings = []
    with connect(addr) as (conn, reader):
        query = frame(op="get", key=f"k{1 + worker:05}")
        conn.sendall(query)
        assert json.loads(reader.readline()) == {"value": "x" * 480}
        ready.wait(timeout=15)
        start = clock()
        for i in range(1000):
            then = clock()
            conn.sendall(query)
            data = reader.readline()
            timings.append(clock() - then)
            assert json.loads(data) == {"value": "x" * 480}
    return start, clock(), timings


def measure(app, db, clients, processes=False):
    samples = []
    if not clients:
        start = clock()
        for i in range(100):
            then = clock()
            value = subprocess.check_output([app, db, "get", f"k{1 + i:05}"])
            samples.append(clock() - then)
            assert value == b"x" * 480 + b"\n"
    else:
        executor = concurrent.futures.ThreadPoolExecutor
        barrier = threading.Barrier
        if processes:
            executor = concurrent.futures.ProcessPoolExecutor
            barrier = multiprocessing.Barrier
        with serve(app, db) as addr, executor(clients, initializer=setup, initargs=(barrier(clients),)) as pool:
            jobs = [pool.submit(run, addr, i) for i in range(clients)]
            results = [job.result() for job in jobs]
            start = min(row[0] for row in results)
            end = max(row[1] for row in results)
            for _, _, times in results:
                samples.extend(times)
    elapsed = (end if clients else clock()) - start
    mode = "serve-processes" if processes else "serve-threads"
    return row(mode if clients else "cli", clients or 1, samples, elapsed)


def row(mode, clients, samples, elapsed, width=1):
    return [mode, clients, width, len(samples),
            round(len(samples) * width * 1e9 / elapsed), round(statistics.median(samples) / 1000, 2),
            round(sorted(samples)[(len(samples) * 95 - 1) // 100] / 1000, 2)]


def writes(app, db, width):
    keys = [f"key{i}" for i in range(1024)]
    changes = [dict(op="put", key=k, value="x" * 64) for k in keys]
    db.write_bytes(b"")
    queries = [frame(**changes[i]) if width == 1 else frame(op="batch", changes=changes[i:i + width])
               for i in range(0, len(keys), width)]
    samples = []
    with serve(app, db) as addr, connect(addr) as (conn, reader):
        start = clock()
        for query in queries:
            then = clock()
            conn.sendall(query)
            data = reader.readline()
            samples.append(clock() - then)
            assert json.loads(data) == {"ok": True}
        elapsed = clock() - start
    assert json.loads(subprocess.check_output([app, db, "get-many", *keys])) == ["x" * 64] * len(keys)
    return row("put" if width == 1 else "batch", 1, samples, elapsed, width)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        db = Path(work) / "db"
        db.write_bytes(fixture(2048))
        writer = csv.writer(sys.stdout, lineterminator="\n")
        writer.writerow(["mode", "clients", "keys_per_request", "requests", "keys_per_sec", "median_us", "p95_us"])
        app = Path(sys.argv[1]).resolve()
        for clients in [0, 1, 8, 32]:
            writer.writerow(measure(app, db, clients))
        for clients in [1, 8, 32]:
            writer.writerow(measure(app, db, clients, processes=True))
        for width in [1, 16, 64]:
            writer.writerow(writes(app, db, width))
