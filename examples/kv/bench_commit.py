"""Measure acknowledged writes and verify the journal after stopping KV."""
from concurrent.futures import ThreadPoolExecutor
import csv
import json
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import threading
import time

from check_service import serve, connect, frame

clock = time.perf_counter_ns


def measure(app, db, clients):
    db.write_bytes(b"")
    ready = threading.Barrier(clients)
    count = 2048 // clients

    def write(index):
        samples = []
        key = str(index)
        queries = [frame(op="put", key=key, value=str(i)) for i in range(count)]
        with connect(address) as (conn, reader):
            ready.wait(timeout=10)
            start = clock()
            for query in queries:
                then = clock()
                conn.sendall(query)
                response = reader.readline()
                samples.append(clock() - then)
                assert json.loads(response) == {"ok": True}
            return start, clock(), samples

    with serve(app, db) as address, ThreadPoolExecutor(clients) as pool:
        results = list(pool.map(write, range(clients)))
    elapsed = max(s[1] for s in results) - min(s[0] for s in results)
    samples = sorted(t for _, _, times in results for t in times)
    keys = list(map(str, range(clients)))
    assert json.loads(subprocess.check_output([app, db, "get-many", *keys])) == [str(count - 1)] * clients
    seen = {key: 0 for key in keys}
    for seq, row in enumerate(db.read_bytes().splitlines(), 1):
        entry = json.loads(row.split(b"\t", 1)[1])
        key = entry["key"]
        assert entry == dict(seq=seq, op="put", key=key, value=str(seen[key]))
        seen[key] += 1
    assert set(seen.values()) == {count}
    return [clients, len(samples), round(len(samples) * 1e9 / elapsed),
            round(statistics.median(samples) / 1000, 2), round(samples[(len(samples) * 95 - 1) // 100] / 1000, 2)]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        db = Path(work) / "db"
        writer = csv.writer(sys.stdout, lineterminator="\n")
        writer.writerow(["run", "version", "clients", "puts", "puts_per_sec", "median_us", "p95_us"])
        labels = ["sync", "async"] if len(sys.argv) == 3 else ["603", "604", "605"]
        apps = list(zip(labels, map(Path, sys.argv[1:]), strict=True))
        for run in range(1, 4):
            for clients in [1, 8, 32]:
                for version, app in apps:
                    writer.writerow([run, version, *measure(app.resolve(), db, clients)])
                apps = apps[1:] + apps[:1]
            if len(apps) == 3:
                apps = apps[1:] + apps[:1]
