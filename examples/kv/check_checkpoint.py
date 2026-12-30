"""Cross-mode checkpoint generations, sparse reads and failure boundaries."""
from pathlib import Path
import fcntl
import json
import random
import subprocess
import sys
import tempfile
import zlib

from bench_blocks import fixture

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve().parent / "src/main.lsyn"


def run(*args, status=0, out=b"", error=b"", changes=None):
    data = b"" if changes is None else json.dumps(changes, separators=(",", ":")).encode()
    result = subprocess.run(args, input=data, capture_output=True, timeout=40)
    assert result.returncode == status, (args, result)
    actual = json.loads(result.stdout) if isinstance(out, list) else result.stdout
    assert actual == out, (args, actual, out)
    assert error in result.stderr if error else not result.stderr, result


def pack(seq, op, key, value):
    body = json.dumps(dict(seq=seq, op=op, key=key, value=value)).encode()
    return str(zlib.adler32(body)).encode() + b"\t" + body + b"\n"


def unpack(raw, generation, expected):
    signature, size, tag, mode, number = raw[:64].splitlines()[0].split(b":")
    assert signature == b"KVC1" and mode == b"p" and int(number) == generation
    offset = 64 + int(size)
    catalog = raw[64:offset]
    assert zlib.adler32(catalog) == int(tag)
    blocks = {}
    pairs = []
    pos = 0
    for page in json.loads(catalog):
        assert page["start"] == pos
        data = raw[offset + pos:offset + pos + page["size"]]
        assert zlib.adler32(data) == page["sum"]
        items = json.loads(data)
        assert 1 <= len(items) <= 64 and items[0]["key"] == page["first"]
        pairs.extend((item["key"], item["value"]) for item in items)
        blocks[page["first"]] = data
        pos += page["size"]
    assert raw[offset + pos:] == b"KVC1-END\n"
    assert pairs == sorted(expected.items())
    return blocks


def check_pages(app, db, base):
    # Reconstruct a pre-598 numbered generation, then split the first page
    # and remove the entire second page. The third must survive byte for byte.
    offset = 64 + int(base[:64].split(b":")[1])
    pages = json.loads(base[64:offset])
    third = pages[2]
    start = offset + third["start"]
    # Extra whitespace distinguishes raw page reuse from re-encoding.
    preserved = b" " + base[start:start + third["size"]]
    third["size"] += 1
    third["sum"] = zlib.adler32(preserved)
    pages[3]["start"] += 1
    catalog = json.dumps(pages, separators=(",", ":")).encode()
    old = f"KVC1:{len(catalog)}:{zlib.adler32(catalog)}:7\n".encode()
    legacy = old.ljust(64, b" ") + catalog + base[offset:start] + b" " + base[start:]
    start = 64 + len(catalog) + third["start"]
    state = {f"k{i:03}": f"v{i}" for i in range(193)}
    tail = b"".join(pack(i, "put", "k000", str(i)) for i in range(1, 513))
    db.write_bytes(legacy + tail)
    run(app, db, "get", "k128", out=b"v128\n")
    changes = [dict(op="delete", key=f"k{i:03}") for i in range(64, 128)]
    changes.extend([dict(op="put", key="", value="left"), dict(op="put", key="雪", value="right"),
                    dict(op="delete", key="k192"), dict(op="put", key="k192", value="back")])
    db.write_bytes(legacy[:start] + b"!" + legacy[start+1:] + tail)
    damaged = db.read_bytes()
    run(app, db, "batch", changes=changes, status=1, error=b"write failed")
    assert db.read_bytes() == damaged
    db.write_bytes(legacy)
    rng = random.Random(598)
    for generation in range(8, 24):
        with db.open("ab") as stream:
            stream.write(tail)
        state["k000"] = "512"
        if generation == 9:
            changes = [dict(op="delete", key=k) for k in state]
        elif generation > 9:
            changes = []
            draft = dict(state)
            for _ in range(180):
                key = f"k{rng.randrange(500):03}"
                if key in draft and rng.randrange(2):
                    changes.append(dict(op="delete", key=key))
                    del draft[key]
                else:
                    value = str(rng.randrange(10000))
                    changes.append(dict(op="put", key=key, value=value))
                    draft[key] = value
        run(app, db, "batch", changes=changes)
        for change in changes:
            if change["op"] == "delete":
                del state[change["key"]]
            else:
                state[change["key"]] = change["value"]
        data = db.read_bytes()
        blocks = unpack(data, generation, state)
        if generation == 8:
            assert blocks["k128"] == preserved and "k064" not in blocks
        run(app, db, "check", out=f"{len(state)} keys, 0 tail records, {len(data)} bytes\n".encode())
        keys = ["", "k000", "k064", "k128", "雪", *state]
        run(app, db, "get-many", *keys, out=[state.get(k) for k in keys])


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    app = root / "kv"
    run(cli, "build", "-O2", source, app)
    journal, db = root / "original", root / "checkpoint"
    expected = {f"k{i:03}": f"v{i}" for i in range(193)}
    rows = [dict(op="put", key=k, value=v) for k, v in expected.items()]
    run(app, journal, "batch", changes=rows)
    original = journal.read_bytes()
    run(cli, "start", source, journal, "checkpoint", db)
    run(app, journal, "checkpoint", db, status=3, error=b"not empty")
    run(app, journal, "checkpoint", journal, status=64, error=b"separate")
    base = db.read_bytes()
    assert base[:5] == b"KVC1:" and base.endswith(b"KVC1-END\n")
    _, size, tag = base[:64].splitlines()[0].split(b":")
    start = 64 + int(size)
    assert zlib.adler32(base[64:start]) == int(tag)
    pages = json.loads(base[64:start])
    assert len(pages) == 4
    run(app, db, "check", out=f"193 keys, 0 tail records, {len(base)} bytes\n".encode())
    run(cli, "start-jit", source, db, "delete", "k000")
    run(app, db, "delete", "k000", status=2)
    run(app, db, "put", "k064", "new")
    delta = [dict(op="delete", key="k065"), dict(op="put", key="k000", value="back"),
             dict(op="delete", key="k000"), dict(op="put", key="", value="雪\n")]
    run(app, db, "batch", changes=delta)
    del expected["k000"], expected["k065"]
    expected.update({"k064": "new", "": "雪\n"})
    committed = db.read_bytes()
    assert committed.startswith(base) and journal.read_bytes() == original
    tail = committed[len(base):]
    for seq, row in enumerate(tail.splitlines(), 1):
        tag, body = row.split(b"\t", 1)
        assert zlib.adler32(body) == int(tag)
        assert json.loads(body.removeprefix(b"B1:"))["seq"] == seq
    assert seq == 3
    keys = ["k000", "k064", "k065", "k066", "k192", "", "k064", "absent"]
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        run(*cmd, db, "get-many", *keys, out=[expected.get(k) for k in keys])
    run(app, db, "check", out=f"192 keys, 3 tail records, {len(committed)} bytes\n".encode())
    for bad in ([dict(op="delete", key="missing")], [delta[0]], [delta[1], delta[2], delta[2]],
                [dict(op="delete", key="k066")] * 2):
        run(app, db, "batch", changes=bad, status=64, error=b"invalid batch")
        assert db.read_bytes() == committed
    for op in ("recover", "snapshot", "checkpoint"):
        dest = root / op.replace("checkpoint", "next")
        run(app, db, op, dest)
        run(app, dest, "get-many", *keys, out=[expected.get(k) for k in keys])
    # A query with repeated keys reads one page and only the journal suffix.
    db.write_bytes(base + pack(1, "put", "new", "tail"))
    cost = 64 + start + pages[0]["size"] + len(b"KVC1-END\n") + db.stat().st_size - len(base)
    assert cost < len(base)
    limited = root / "limited"
    run(cli, "build", "--file-io-bytes", str(cost), source, limited)
    run(limited, db, "get-many", "k001", "new", "k001", out=["v1", "tail", "v1"])
    run(limited, db, "get-many", "k001", "k192", status=1, error=b"E_LIMIT")
    # Sixteen records touch just one page. Reading another live key on
    # that page must fit one decode, even across record boundaries.
    deletions = b"".join(pack(i + 1, "delete", f"k{i:03}", "") for i in range(16))
    history = base + deletions
    db.write_bytes(history)
    page_cost = start + pages[0]["size"] + len(b"KVC1-END\n") + len(deletions) + 64
    for extra in (0, -1):
        flags = ["--file-io-bytes", str(page_cost + extra)]
        run(cli, "start", *flags, source, db, "get-many", "k000", "k063",
            status=1 if extra else 0, out=b"" if extra else [None, "v63"],
            error=b"E_LIMIT" if extra else b"")
    # Appending verifies every remaining page once. The last header is
    # compared under lock. A new delete or batch also checks before saving.
    def budgeted_write(before, command, changes=None, extra_header=0):
        db.write_bytes(before)
        run(app, db, *command, changes=changes)
        after = db.read_bytes()
        stdin = len(json.dumps(changes, separators=(",", ":")).encode()) if changes else 0
        written = len(after) - len(before) if after.startswith(before) else len(after)
        amount = len(before) + 64 + extra_header + stdin + written
        for extra in (0, -1):
            db.write_bytes(before)
            run(cli, "start", "--file-io-bytes", str(amount + extra), source, db, *command,
                changes=changes, status=1 if extra else 0, error=b"E_LIMIT" if extra else b"")
            assert db.read_bytes() == (before if extra else after)

    budgeted_write(history, ["put", "fresh", "value"])
    budgeted_write(history, ["delete", "k064"], extra_header=64)
    budgeted_write(history, ["batch"], [dict(op="delete", key="k016"), dict(op="delete", key="k128")], 64)
    rotation = history + b"".join(pack(i, "put", "latest", str(i)) for i in range(17, 513))
    budgeted_write(rotation, ["batch"], [dict(op="delete", key="k016"), dict(op="delete", key="k128")], 64)
    # A cached page must never excuse damage to a page that was not read.
    at = start + pages[2]["start"]
    broken_history = history[:at] + b"!" + history[at+1:]
    db.write_bytes(broken_history)
    run(app, db, "put", "fresh", "value", status=1, error=f"byte {at}: page checksum mismatch".encode())
    assert db.read_bytes() == broken_history
    # Full lines are never silently skipped, even with a valid checksum.
    for bad in (pack(4, "delete", "missing", ""), pack(5, "put", "a", "x"), b"bad\n"):
        db.write_bytes(committed + bad)
        run(app, db, "get", "k064", status=1, error=f"invalid record at byte {len(committed)}".encode())
    last = pack(4, "put", "k064", "later")
    for cut in range(1, len(last)):
        db.write_bytes(committed + last[:cut])
        run(app, db, "get", "k064", out=b"new\n", error=f"incomplete record at byte {len(committed)}".encode())
    for args in (["put", "x", "y"], ["checkpoint", root / "partial"], ["check"]):
        run(app, db, *args, status=4, error=b"incomplete")
    run(app, db, "recover", root / "clean")
    run(app, root / "clean", "get-many", *keys, out=[expected.get(k) for k in keys])
    damaged = start + pages[-1]["start"]
    broken = base[:damaged] + b"!" + base[damaged + 1:]
    db.write_bytes(broken)
    run(app, db, "get", "k001", out=b"v1\n")
    for args in (["get", "k192"], ["check"], ["put", "a", "b"], ["recover", root / "bad"]):
        run(app, db, *args, status=1, error=f"byte {damaged}: page checksum mismatch".encode())
    assert db.read_bytes() == broken
    for bad in (base[:-1], base[:64], base[:64] + b"!" + base[65:], base[:start]):
        db.write_bytes(bad)
        run(app, db, "get", "k001", status=1, error=b"invalid or unreadable snapshot")
    # Independent state model with duplicate keys and a frame spanning reads.
    db.write_bytes(committed)
    rng = random.Random(596)
    for turn in range(6):
        changes = []
        for i in range(200):
            key = f"k{rng.randrange(256):03}"
            if i and key in expected and rng.randrange(3) == 0:
                del expected[key]
                changes.append(dict(op="delete", key=key))
            else:
                value = "x" * 70000 if not (turn or i) else f"{turn}/{i}"
                expected[key] = value
                changes.append(dict(op="put", key=key, value=value))
        run(app, db, "batch", changes=changes)
        requested = [f"k{i:03}" for i in range(256)]
        run(app, db, "get-many", *requested, out=[expected.get(k) for k in requested])
    run(app, db, "checkpoint", root / "final")
    run(app, root / "final", "get-many", *requested, out=[expected.get(k) for k in requested])
    empty = root / "empty"
    empty.touch()
    run(app, empty, "checkpoint", root / "zero")
    run(app, root / "zero", "put", "", "")
    run(app, root / "zero", "get", "", out=b"\n")
    # Rotate only when a valid mutation arrives. Read-only and failed calls
    # leave the original bytes intact, including a torn trailing frame.
    ready = base + b"".join(pack(i, "put", "k000", str(i)) for i in range(1, 513))
    db.write_bytes(ready)
    run(app, db, "get", "k000", out=b"512\n")
    run(app, db, "batch", changes=[dict(op="delete", key="gone")], status=64, error=b"invalid batch")
    assert db.read_bytes() == ready
    db.write_bytes(ready + b"torn")
    run(app, db, "put", "k001", "x", status=4, error=b"incomplete")
    assert db.read_bytes() == ready + b"torn"
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        db.write_bytes(ready)
        run(*cmd, db, "batch", changes=[dict(op="delete", key="k064"), dict(op="put", key="added", value="yes")])
        rotated = db.read_bytes()
        assert rotated[:64].splitlines()[0].endswith(b":1") and rotated.endswith(b"KVC1-END\n")
        run(app, db, "check", out=f"193 keys, 0 tail records, {len(rotated)} bytes\n".encode())
        run(app, db, "get-many", "k000", "k064", "added", out=["512", None, "yes"])
    run(app, db, "put", "more", "ok")
    assert json.loads(db.read_bytes()[len(rotated):].split(b"\t")[1])["seq"] == 1
    db.write_bytes(rotated + pack(1, "put", "large", "a" * 1048576))
    run(app, db, "delete", "large")
    assert db.read_bytes()[:64].splitlines()[0].endswith(b":2") and db.read_bytes().endswith(b"KVC1-END\n")
    run(app, db, "get", "large", status=2)
    # Same size, different prefix. Both conditional operations must fail.
    probe = root / "probe.lsyn"
    probe.write_text("""@entry
function main(args: List[Text]) -> ExitStatus:
    val path = args[0]
    match files.replace_bytes(path, b"xyz", 3, b"abc"):
        case Ok(false):
            match files.append_bytes(path, b"!", 3, b"abc"):
                case Ok(false):
                    return ExitStatus(0)
                case Ok(true) | Err(_):
                    return ExitStatus(1)
        case Ok(true) | Err(_):
            return ExitStatus(1)
""")
    db.write_bytes(b"def")
    run(cli, "start", probe, db)
    assert db.read_bytes() == b"def"
    # A writer queued on the old inode must not report a successful append
    # after another process publishes a replacement of exactly the same size.
    probe.write_text("""@entry
function main(args: List[Text]) -> ExitStatus:
    match files.append_bytes(args[0], b"!", 3, b"abc"):
        case Ok(false):
            return ExitStatus(0)
        case Ok(true) | Err(_):
            return ExitStatus(1)
""")
    queued = root / "queued"
    run(cli, "build", probe, queued)
    db.write_bytes(b"abc")
    with db.open("r+b") as old:
        fcntl.flock(old, fcntl.LOCK_EX)
        child = subprocess.Popen([queued, db])
        try:
            child.wait(timeout=0.15)
            raise AssertionError("append did not wait for the inode lock")
        except subprocess.TimeoutExpired:
            pass
        replacement = root / "replacement"
        replacement.write_bytes(b"def")
        replacement.replace(db)
        fcntl.flock(old, fcntl.LOCK_UN)
        assert child.wait(timeout=10) == 0 and old.read() == b"abc" and db.read_bytes() == b"def"
    # Refuse to split a live checkpoint with hard links into divergent files.
    db.write_bytes(ready)
    alias = root / "alias"
    alias.hardlink_to(db)
    run(app, db, "put", "x", "y", status=1, error=b"write failed")
    assert db.read_bytes() == alias.read_bytes() == ready
    alias.unlink()
    # Batches open the generation before consuming stdin. Late writers may
    # observe an already committed change. Only successful keys may appear.
    race = root / "race"
    race.write_bytes(ready)
    children = [subprocess.Popen([app, race, "batch"], stdin=subprocess.PIPE, stderr=subprocess.PIPE)
                for _ in range(12)]
    names = [f"writer{i}" for i in range(len(children))]
    for child, key in zip(children, names):
        child.stdin.write(json.dumps([dict(op="put", key=key, value=key)]).encode())
        child.stdin.close()
    codes = [child.wait(timeout=30) for child in children]
    assert set(codes) <= {0, 3} and 0 in codes, codes
    run(app, race, "get-many", *names, out=[key if code == 0 else None for key, code in zip(names, codes)])
    count = codes.count(0)
    run(app, race, "check", out=f"{193+count} keys, {count-1} tail records, {race.stat().st_size} bytes\n".encode())
    check_pages(app, db, base)
    # Output is over 1 MB, but no single header, page or record exceeds 64 KiB.
    small = root / "small"
    run(cli, "build", "--blob-bytes", "65536", source, small)
    large = fixture(2048)
    db.write_bytes(large)
    run(small, db, "put", "k00001", "new")
    updated = db.read_bytes()
    assert len(updated) > 1_000_000 and updated.endswith(b"KVC1-END\n")
    # Two shorter values must not move any of the following 31 pages.
    start = 64 + int(large[:64].split(b":")[1])
    pages = json.loads(large[64:start])
    assert start == 64 + int(updated[:64].split(b":")[1])
    assert json.loads(updated[64:start])[1:] == pages[1:]
    pos = start + pages[1]["start"]
    assert large[pos:len(updated)] == updated[pos:]
    for op in ("checkpoint", "snapshot", "recover"):
        dest = root / ("small-" + op)
        run(small, db, op, dest)
        assert dest.stat().st_size > 1_000_000
        run(small, dest, "get-many", "k00000", "k00001", "k02047", out=["512", "new", "x" * 480])
    # Exhaust both admission budgets. Keep all data accessible, including
    # non-adjacent repeated requests for pages with no resident values.
    wide = fixture(4096).split(b"KVC1-END\n")[0] + b"KVC1-END\n"
    removed = [i * 64 for i in range(64)]
    rows = [pack(i, "delete", f"k{k:05}", "") for i, k in enumerate(removed, 1)]
    db.write_bytes(wide + b"".join(rows))
    probes = [4095, 0, 257, 256, 4095, 257, 1, 4032, 4033]
    run(app, db, "get-many", *(f"k{i:05}" for i in probes),
        out=[None if i in removed else "x" * 480 for i in probes])
    # A missing key after the last page must fail even when caching is full.
    before = db.read_bytes()
    run(app, db, "batch", changes=[dict(op="delete", key="zzz")], status=64, error=b"invalid batch")
    assert db.read_bytes() == before
    # Interleave two uncached pages. Even with no space left in the
    # cache the batch should read each only once for delete validation.
    changes = [dict(op="delete", key=f"k{page*64+i:05}") for i in range(1, 51) for page in (62, 63)]
    run(app, db, "batch", changes=changes)
    appended = db.read_bytes()
    db.write_bytes(before)
    catalog = json.loads(wide[64:64 + int(wide[:64].split(b":")[1])])
    # Both pages are read again for the batch. Verification marks cover
    # the commit scan even when no decoded data could be retained.
    extra = sum(page["size"] for page in catalog[-2:])
    budget = len(appended) + 128 + extra + len(json.dumps(changes, separators=(",", ":")).encode())
    run(cli, "start-jit", "--file-io-bytes", str(budget), source, db, "batch", changes=changes)
    assert db.read_bytes() == appended
    # Remove all remaining entries in one key-only page, resurrect one
    # value and keep surviving values on other partially deleted pages.
    for i in range(257, 320):
        rows.append(pack(len(rows)+1, "delete", f"k{i:05}", ""))
    while len(rows) < 512:
        rows.append(pack(len(rows)+1, "put", "k00258", "restored"))
    db.write_bytes(wide + b"".join(rows))
    run(app, db, "put", "end", "ok")
    final = db.read_bytes()
    state = {f"k{i:05}": "x" * 480 for i in range(4096) if i not in removed and not 256 <= i < 320}
    state.update(k00258="restored", end="ok")
    unpack(final, 1, state)
    run(app, db, "check", out=f"{len(state)} keys, 0 tail records, {len(final)} bytes\n".encode())
    # Page 0 and page 8192 share the same verification slot and bit.
    # A large deleted key forces page 0 into the marker-only tier.
    huge = "b" * 262144
    blocks, catalog = bytearray(), []
    for i in range(8193):
        pairs = [dict(key=f"k{i:05}", value="")] if i else [dict(key="a", value=""), dict(key=huge, value="")]
        raw = json.dumps(pairs).encode()
        catalog.append(dict(first=pairs[0]["key"], size=len(raw), start=len(blocks), sum=zlib.adler32(raw)))
        blocks.extend(raw)
    catalog_data = json.dumps(catalog).encode()
    header = f"KVC1:{len(catalog_data)}:{zlib.adler32(catalog_data)}:p:1\n".encode().ljust(64)
    blocks[-1] = ord("!")
    damaged = header + catalog_data + blocks + b"KVC1-END\n" + pack(1, "delete", huge, "")
    db.write_bytes(damaged)
    offset = 64 + len(catalog_data) + catalog[-1]["start"]
    run(app, db, "put", "x", "y", status=1, error=f"byte {offset}: page checksum mismatch".encode())
    assert db.read_bytes() == damaged
    print("checkpoint checks passed")
