"""Measure the longest concurrent get during a single checkpoint rotation."""
import csv
import json
from pathlib import Path
import sys
import tempfile
import time

from bench_blocks import fixture
from check_service import connect, frame, request, serve

clock = time.perf_counter_ns


def measure(app, db, initial):
    db.write_bytes(initial)
    with serve(app, db) as addr, connect(addr) as writer, connect(addr) as probe:
        assert request(writer, op="get", key="k00000") == {"value": "512"}
        assert request(probe, op="get", key="new") == {"value": None}
        put = frame(op="put", key="new", value="yes")
        get = frame(op="get", key="new")
        times = []
        start = clock()
        writer[0].sendall(put)
        while True:
            then = clock()
            probe[0].sendall(get)
            result = json.loads(probe[1].readline())
            times.append(clock() - then)
            if result == {"value": "yes"}:
                break
            assert result == {"value": None} and clock() - start < 10_000_000_000
        assert json.loads(writer[1].readline()) == {"ok": True}
        elapsed = clock() - start
        assert request(probe, op="get", key="new") == {"value": "yes"}
    return [len(times) - 1, round(max(times) / 1e6, 3), round(elapsed / 1e6, 3)]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        db = Path(work) / "db"
        out = csv.writer(sys.stdout, lineterminator="\n")
        out.writerow(["run", "keys", "adr", "old_reads", "max_get_ms", "visible_and_acked_ms"])
        apps = list(zip(["605", "606"], map(Path, sys.argv[1:]), strict=True))
        for keys in [2048, 16384]:
            initial = fixture(keys)
            for run in range(1, 8):
                reference = None
                for adr, app in apps:
                    times = measure(app.resolve(), db, initial)
                    data = db.read_bytes()
                    assert data.endswith(b"KVC1-END\n")
                    if reference is not None:
                        assert data == reference
                    reference = data
                    out.writerow([run, keys, adr, *times])
                apps.reverse()
