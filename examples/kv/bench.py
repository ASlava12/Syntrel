"""One CLI invocation per transaction or query. Emit raw elapsed time in ms."""
import argparse
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

parser = argparse.ArgumentParser()
parser.add_argument("compiler", type=Path)
parser.add_argument("--sqlite", default="sqlite3")
parser.add_argument("--rounds", type=int, default=5)
parser.add_argument("--sizes", type=int, nargs="+", default=[32, 256, 1024])
args = parser.parse_args()
if args.rounds < 1 or min(args.sizes) < 1:
    parser.error("sizes and rounds must be positive")


def timed(command, data=b""):
    start = time.perf_counter_ns()
    proc = subprocess.run(command, input=data, capture_output=True, timeout=120, check=True)
    elapsed = (time.perf_counter_ns() - start) / 1e6
    if proc.stderr:
        raise RuntimeError(proc.stderr)
    return elapsed, proc.stdout


def transaction(changes):
    # Only generated ASCII identifiers and values occur in this SQL literal.
    payload = json.dumps(changes, separators=(",", ":"))
    assert "'" not in payload
    sql = f"""PRAGMA synchronous=FULL;
BEGIN IMMEDIATE;
INSERT OR REPLACE INTO kv(k,v)
SELECT json_extract(value,'$.key'), json_extract(value,'$.value')
FROM json_each('{payload}');
COMMIT;
"""
    return payload.encode(), sql.encode()


def measure(engine, root, size):
    db = root / engine
    sqlite = [args.sqlite, "-batch", "-bail", "-init", "/dev/null", db]
    kv = [app, db]
    if engine == "sqlite":
        timed(sqlite, b"CREATE TABLE kv(k TEXT PRIMARY KEY, v TEXT NOT NULL);")
    else:
        db.touch()
    keys = [f"k{i:06}" for i in range(size)]
    expected = {}
    timings = {}
    for op, group in (("insert", keys), ("update", keys[::4])):
        changes = [dict(op="put", key=k, value=op + k + "x" * 24) for k in group]
        payload, sql = transaction(changes)
        elapsed, output = timed(sqlite, sql) if engine == "sqlite" else timed([*kv, "batch"], payload)
        assert not output
        expected.update((item["key"], item["value"]) for item in changes)
        timings[op] = elapsed
    snapshot = root / "index"
    if engine == "kv":
        elapsed, output = timed([*kv, "snapshot", snapshot])
        assert not output
        timings["snapshot"] = elapsed
    for op, selected in (("read1", keys[-1:]), ("read_all", keys)):
        query = json.dumps(selected)
        sql = f"""SELECT json_group_array(v) FROM
(SELECT kv.v FROM json_each('{query}') AS names
LEFT JOIN kv ON kv.k=names.value ORDER BY names.key);"""
        elapsed, output = timed(sqlite, sql.encode()) if engine == "sqlite" else timed([*kv, "get-many", *selected])
        assert json.loads(output) == [expected[k] for k in selected]
        timings[op] = elapsed
        if engine == "kv":
            elapsed, output = timed([app, snapshot, "get-many", *selected])
            assert json.loads(output) == [expected[k] for k in selected]
            timings["snapshot_" + op] = elapsed
    return timings


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "kv"
    subprocess.run([args.compiler.resolve(), "build", "-O2", Path(__file__).parent.resolve(), app],
                   check=True, timeout=120, stdout=sys.stderr)
    subprocess.run([args.sqlite, "-version"], check=True, stdout=sys.stderr)
    writer = csv.writer(sys.stdout, lineterminator="\n")
    fields = ("insert", "update", "read1", "read_all", "snapshot", "snapshot_read1", "snapshot_read_all")
    writer.writerow(["keys", "round", "engine", *(f + "_ms" for f in fields)])
    for size in args.sizes:
        for i in range(args.rounds + 1):
            root = Path(work) / f"{size}-{i}"
            root.mkdir()
            for engine in (("kv", "sqlite") if i % 2 else ("sqlite", "kv")):
                times = measure(engine, root, size)
                if i:
                    writer.writerow([size, i, engine, *(f"{times[f]:.4f}" if f in times else "" for f in fields)])
                    sys.stdout.flush()
