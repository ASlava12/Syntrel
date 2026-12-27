"""Measure checkpoint publication, the first lookup and reads under contention."""
import csv
import fcntl
from pathlib import Path
import sys
import tempfile
import threading
import time

from bench_blocks import fixture
from check_service import connect, frame, request, serve

clock = time.perf_counter_ns


def measure(app, db, initial):
    db.write_bytes(initial)
    with serve(app, db) as addr, connect(addr) as writer, connect(addr) as reader:
        assert request(reader, op="get", key="k00000") == {"value": "512"}
        start = clock()
        assert request(writer, op="put", key="new", value="yes") == {"ok": True}
        committed = clock()
        assert request(reader, op="get", key="new") == {"value": "yes"}
        observed = clock()
    rotated = db.read_bytes()
    assert rotated[:64].splitlines()[0].endswith(b":p:1")
    return [round((committed - start) / 1e6, 3), round((observed - committed) / 1e6, 3)], rotated


def contend(app, db, initial):
    db.write_bytes(initial)
    with serve(app, db) as addr, connect(addr) as writer, connect(addr) as reader, db.open("rb") as held:
        assert request(reader, op="get", key="new") == {"value": None}
        fcntl.flock(held, fcntl.LOCK_EX)
        unlock = threading.Timer(0.2, fcntl.flock, args=(held, fcntl.LOCK_UN))
        unlock.start()
        try:
            writer[0].sendall(frame(op="put", key="new", value="yes"))
            time.sleep(0.05)
            start = clock()
            reply = request(reader, op="get", key="new")
            elapsed = clock() - start
        finally:
            unlock.join()
        assert writer[1].readline() == b'{"ok":true}\n'
        assert request(reader, op="get", key="new") == {"value": "yes"}
        assert reply in ({"value": None}, {"value": "yes"})
        return [round(elapsed / 1e6, 3), "old" if reply == {"value": None} else "new"]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        db = Path(work) / "db"
        output = csv.writer(sys.stdout, lineterminator="\n")
        output.writerow(["run", "keys", "adr", "put_ms", "next_get_ms", "contended_get_ms", "observed"])
        versions = list(zip(["604", "605"], map(Path, sys.argv[1:]), strict=True))
        for keys in (2048, 16384):
            initial = fixture(keys)
            for run in range(1, 6):
                reference = None
                for adr, app in versions:
                    times, data = measure(app.resolve(), db, initial)
                    if reference is not None:
                        assert data == reference
                    reference = data
                    probe = contend(app.resolve(), db, initial)
                    output.writerow([run, keys, adr, *times, *probe])
                versions.reverse()
