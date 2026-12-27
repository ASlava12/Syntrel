"""Race multi-page lookups against twenty rotations of a private checkpoint."""
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib

app = Path(sys.argv[1]).resolve()
keys = [f"{i:04}" for i in range(0, 1024, 64)]


def batch(path, names, value):
    changes = [dict(op="put", key=k, value=value) for k in names]
    subprocess.run([app, path, "batch"], input=json.dumps(changes).encode(), check=True, timeout=30)


def frame(i):
    body = json.dumps(dict(seq=i, op="put", key="foo", value="v")).encode()
    return str(zlib.adler32(body)).encode() + b"\t" + body + b"\n"


def read(db):
    results = Counter()
    previous = 0
    for _ in range(80):
        res = subprocess.run([app, db, "get-many", *keys], capture_output=True, timeout=30)
        assert res.returncode in (0, 3), res
        if res.returncode == 0:
            row = json.loads(res.stdout)
            assert len(row) == len(keys) and len(set(row)) == 1, row
            assert previous <= int(row[0]) <= 20, row
            previous = int(row[0])
        else:
            assert not res.stdout
        results[res.returncode] += 1
    assert results[0] > 0
    return results


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    plain, db = root / "plain", root / "checkpoint"
    batch(plain, [f"{i:04}" for i in range(1024)], "0")
    subprocess.run([app, plain, "checkpoint", db], check=True, timeout=30)
    # One writer. Seed complete frames before the next batch to reach
    # the threshold without launching 512 extra processes per generation.
    suffix = b"".join(frame(i) for i in range(1, 513))
    with ThreadPoolExecutor(4) as pool:
        futures = [pool.submit(read, db) for _ in range(4)]
        for gen in range(1, 21):
            with db.open("ab") as stream:
                stream.write(suffix)
            batch(db, keys, str(gen))
            assert db.read_bytes()[:64].splitlines()[0].endswith(f":{gen}".encode())
        counts = sum((x.result() for x in futures), Counter())
        assert json.loads(subprocess.check_output([app, db, "get-many", *keys])) == ["20"] * len(keys)
        print(f"{counts[0]} consistent reads, {counts[3]} conflicts")
