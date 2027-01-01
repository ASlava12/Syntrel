"""Cross-mode replay, torn writes, independent checksum and competing appends."""
import json
import random
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib
from check_snapshot import check as check_snapshots

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve().parent / "src/main.lsyn"


def run(*args, status=0, out=b"", error=b"", data=b""):
    result = subprocess.run(args, input=data, capture_output=True, timeout=30)
    assert result.returncode == status, (args, result)
    if isinstance(out, list):
        assert json.loads(result.stdout) == out, (args, result)
    else:
        assert result.stdout == out, (args, result)
    assert (error in result.stderr if error else not result.stderr), (args, result)


def pack(entry):
    body = json.dumps(entry).encode()
    return str(zlib.adler32(body)).encode() + b"\t" + body + b"\n"


def batch_fixture():
    changes = [dict(op="put", key="a", value="1"), dict(op="delete", key="a"),
               dict(op="put", key="a", value=""), dict(op="put", key="b", value="雪\nB1:")]
    payload = json.dumps(changes).encode()
    answer = ["", None, "雪\nB1:", ""]
    return changes, payload, answer


def check_batches(root, app):
    changes, payload, answer = batch_fixture()
    for i, cmd in enumerate(([cli, "start", source], [cli, "start-jit", source], [app])):
        batch = root / f"batch{i}"
        run(*cmd, batch, "batch", data=b"[]", status=64, error=b"invalid batch")
        assert not batch.exists()
        run(*cmd, batch, "batch", data=payload)
        tag, body = batch.read_bytes().removesuffix(b"\n").split(b"\t", 1)
        assert int(tag) == zlib.adler32(body) and body.startswith(b"B1:")
        assert json.loads(body[3:])["seq"] == 1
        run(*cmd, batch, "get-many", "a", "missing", "b", "a", out=answer)
        run(*cmd, batch, "put", "other", "x")
        run(*cmd, batch, "batch", data=payload)
        committed = batch.read_bytes()
        assert len(committed.splitlines()) == 3
        for bad in ([dict(op="put", key="a")], [dict(op="delete", key="a", value="bad")],
                    [changes[0], changes[1], changes[1]], [dict(op="unknown", key="b")]):
            run(*cmd, batch, "batch", data=json.dumps(bad).encode(), status=64, error=b"invalid batch")
        run(*cmd, batch, "batch", data=b'[{"op":"delete","key":"a","typo":1}]',
            status=64, error=b"JSON array")
        assert batch.read_bytes() == committed
        clean = root / f"clean{i}"
        run(*cmd, batch, "recover", clean)
        run(*cmd, clean, "get-many", "a", "missing", "b", "a", out=answer)


def check_records(root, app):
    for i, cmd in enumerate(([cli, "start", source], [cli, "start-jit", source], [app])):
        db = root / f"data{i}"
        dest = root / f"recovered{i}"
        run(*cmd, db, "put", "a", "old")
        run(*cmd, db, "put", "a", "雪\t\nλ")
        run(*cmd, db, "put", "b", "")
        run(*cmd, db, "get", "b", out=b"\n")
        run(*cmd, db, "delete", "b")
        run(*cmd, db, "get", "b", status=2)
        original = db.read_bytes()
        run(*cmd, db, "check", out=f"4 records, {len(original)} bytes\n".encode())
        for seq, row in enumerate(original.splitlines(), 1):
            tag, body = row.split(b"\t", 1)
            assert int(tag) == zlib.adler32(body) and json.loads(body)["seq"] == seq
        torn = original + b'123\t{"seq":5,"key":"\xe2'
        db.write_bytes(torn)
        run(*cmd, db, "get", "a", out="雪\t\nλ\n".encode(), error=b"incomplete")
        run(*cmd, db, "put", "a", "lost", status=4, error=b"incomplete")
        run(*cmd, db, "check", status=4, error=b"incomplete")
        run(*cmd, db, "recover", dest)
        run(*cmd, db, "recover", dest, status=3, error=b"not empty")
        assert db.read_bytes() == torn and len(dest.read_bytes().splitlines()) == 1
        run(*cmd, dest, "get", "a", out="雪\t\nλ\n".encode())
        db.write_bytes(original.replace(b"old", b"bad"))
        run(*cmd, db, "recover", root / "bad", status=1, error=b"invalid record at byte 0")
        assert not (root / "bad").exists()


def check_replay(root, app):
    _, payload, answer = batch_fixture()
    db = root / "torn"
    # Full-document binding spent more than 600 KiB of list budget on
    # either operation. Replay now only retains the draft and one change.
    group = [dict(op="put", key=f"k{i:05}", value=f"v{i}") for i in range(64)]
    raw_batch = json.dumps(group, separators=(",", ":")).encode()
    limited_db = root / "limited-batch"
    for limit, command, expected in [(262144, ["batch"], b""), (32768, ["get", "k00063"], b"v63\n")]:
        exe = root / f"batched-{limit}"
        limits = ["--list-live-bytes", str(limit)]
        run(cli, "build", *limits, source, exe)
        for cmd in ([cli, "start", *limits, source], [cli, "start-jit", *limits, source], [exe]):
            if command == ["batch"]:
                limited_db.unlink(missing_ok=True)
            run(*cmd, limited_db, *command, out=expected, data=raw_batch if not expected else b"")

    entry = dict(seq=1, op="put", key="test", value="value")
    for changes in (dict(seq=2), dict(extra=1), dict(op="bad"), dict(op="delete")):
        db.write_bytes(pack(entry | changes))
        run(app, db, "check", status=1, error=b"invalid record")
    # Tear the final entry at every byte. Recovery must preserve the prior value.
    first, last = pack(entry), pack(entry | dict(seq=2, value="updated"))
    db.write_bytes(first)
    run(app, db, "batch", data=payload)
    full = db.read_bytes()
    assert full.startswith(first)
    for stop in range(len(first) + 1, len(full)):
        db.write_bytes(full[:stop])
        run(app, db, "get-many", "test", "a", "b", out=b'["value",null,null]\n', error=b"incomplete")
    db.write_bytes(full)
    run(app, db, "get-many", "a", "missing", "b", "a", out=answer)
    for offset in range(1, len(last)):
        db.write_bytes(first + last[:offset])
        run(app, db, "get", "test", out=b"value\n", error=b"incomplete")
    # Race appenders with the same generation. Only one can commit.
    race = root / "race.lsyn"
    race.write_text('''@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    if files.append_bytes(args[0], args[1].encode_utf8(), 0)?:
        return Ok(ExitStatus(0))
    return Ok(ExitStatus(3))
''')
    writer = root / "writer"
    run(cli, "build", race, writer)
    target = root / "target"
    children = [subprocess.Popen([writer, target, str(i)]) for i in range(12)]
    codes = [child.wait(timeout=10) for child in children]
    assert sorted(codes) == [0] + [3] * 11 and target.read_text() == str(codes.index(0))

    # A size conflict must not spend the remaining write budget.
    probe = root / "append.lsyn"
    probe.write_text(r'''@entry
function main(args: List[Text]) -> Result[Unit, FileError]:
    val path = args[0]
    assert files.append_bytes(path, b"\x00\xff", 0)?
    assert not files.append_bytes(path, b"z", 0)?
    assert files.append_bytes(path, b"z", 2)?
    return Ok(())
''')
    for budget in (2, 3):
        flags = ["--file-io-bytes", str(budget)]
        run(cli, "build", *flags, probe, writer)
        for cmd in ([cli, "start", *flags, probe], [cli, "start-jit", *flags, probe], [writer]):
            target.unlink()
            if budget == 2:
                run(*cmd, target, status=1, error=b"E_LIMIT")
                assert target.read_bytes() == b"\0\xff"
            else:
                run(*cmd, target)
                assert target.read_bytes() == b"\0\xffz"
    link = root / "link"
    link.symlink_to(target)
    run(writer, link, status=1, error=b"InvalidPath")
    assert target.read_bytes() == b"\0\xffz"

    # Differential replay across process restarts and a 64 KiB input boundary.
    db = root / "history"
    snapshot = root / "snapshot"
    expected = {}
    for step in range(48):
        key = f"k{step * 5 % 11}"
        if step % 4 == 3 and key in expected:
            run(app, db, "delete", key)
            del expected[key]
        else:
            expected[key] = f"value {step}\nλ"
            run(app, db, "put", key, expected[key])
    expected["large"] = "界" * 23000
    run(app, db, "put", "large", expected["large"])
    run(app, db, "recover", snapshot)
    for path in (db, snapshot):
        for key in [f"k{i}" for i in range(11)] + ["large"]:
            if key in expected:
                run(app, path, "get", key, out=(expected[key] + "\n").encode())
            else:
                run(app, path, "get", key, status=2)
    assert len(snapshot.read_bytes().splitlines()) == len(expected)
    run(app, db, "snapshot", root / "large.idx")
    run(app, root / "large.idx", "get", "large", out=(expected["large"] + "\n").encode())

    # Cross page boundaries in both directions. Compare the journal,
    # compacted log and immutable snapshot against an independent dictionary.
    rng = random.Random(589)
    mixed = root / "mixed"
    keys = [f"key-{i:04}" for i in range(513)]
    rng.shuffle(keys)
    state = {}
    for turn in range(4):
        ops = []
        for key in (keys if turn == 0 else rng.choices(keys, k=700)):
            if key in state and rng.random() < 0.63:
                ops.append(dict(op="delete", key=key))
                del state[key]
            else:
                value = f"{turn}雪{len(ops)}"
                ops.append(dict(op="put", key=key, value=value))
                state[key] = value
        run(app, mixed, "batch", data=json.dumps(ops).encode())
        run(app, mixed, "get-many", *keys, out=[state.get(k) for k in keys])
    original = mixed.read_bytes()
    bad = [dict(op="delete", key=k) for k in state] + [dict(op="delete", key="absent")]
    run(app, mixed, "batch", data=json.dumps(bad).encode(), status=64, error=b"invalid batch")
    assert mixed.read_bytes() == original
    for op in ("recover", "snapshot"):
        copy = root / f"mixed-{op}"
        run(app, mixed, op, copy)
        run(app, copy, "get-many", *keys, out=[state.get(k) for k in keys])
    compacted = [json.loads(row.split(b"\t", 1)[1]) for row in (root / "mixed-recover").read_bytes().splitlines()]
    assert [(row["key"], row["value"]) for row in compacted] == sorted(state.items())



def check_index(root, app):
    # The snapshot is a separate, immutable generation. Its first page must
    # remain readable without spending the I/O budget of the whole database.
    for i, cmd in enumerate(([cli, "start", source], [cli, "start-jit", source], [app])):
        db = root / f"pages{i}"
        index = root / f"pages{i}.idx"
        rows = [dict(op="put", key=f"k{n:03}", value=f"v{n}") for n in reversed(range(131))]
        run(*cmd, db, "batch", data=json.dumps(rows).encode())
        run(*cmd, db, "snapshot", index)
        run(*cmd, index, "check", out=b"131 keys\n")
        run(*cmd, index, "get-many", "k064", "k063", "k130", "k000", "k064", "k131", "a",
            out=["v64", "v63", "v130", "v0", "v64", None, None])
        run(*cmd, index, "get", "absent", status=2)
        run(*cmd, db, "put", "k063", "new")
        run(*cmd, index, "get", "k063", out=b"v63\n")
        run(*cmd, db, "get", "k063", out=b"new\n")
        raw = index.read_bytes()
        run(*cmd, index, "put", "k063", "bad", status=1, error=b"invalid record")
        run(*cmd, db, "snapshot", index, status=3, error=b"not empty")
        assert index.read_bytes() == raw
        magic, size, tag = raw[:64].splitlines()[0].split(b":")
        base = 64 + int(size)
        assert magic == b"KVI1" and int(tag) == zlib.adler32(raw[64:base])
        pages = json.loads(raw[64:base])
        assert [p["first"] for p in pages] == ["k000", "k064", "k128"]
        for page in pages:
            start = base + page["start"]
            assert zlib.adler32(raw[start:start + page["size"]]) == page["sum"]
        cost = base + pages[0]["size"] + len(b"KVI1-END\n")
        assert cost < len(raw)
        # Rebuilding a Map by inserting 64 decoded items exhausted this
        # work budget. Keep the I/O limit separate to isolate its failure.
        # The array reader retains only one temporary JSON tree.
        budgets = ["--list-work-bytes", "200000", "--list-live-bytes", "32768"]
        if i < 2:
            work_limited = [*cmd[:2], *budgets, source]
            limited = [*cmd[:2], "--file-io-bytes", str(cost), source]
        else:
            work_limited = [root / "work-limited"]
            run(cli, "build", *budgets, source, *work_limited)
            limited = [root / "limited"]
            run(cli, "build", "--file-io-bytes", str(cost), source, *limited)
        run(*work_limited, index, "get", "k000", out=b"v0\n")
        run(*limited, index, "get-many", "k000!", "k000", "k063", "k063!", "k000", "k001!",
            out=[None, "v0", "v63", None, "v0", None])
        run(*limited, index, "get-many", "k000", "k064", status=1, error=b"E_LIMIT")
        # A partial lookup skips the last page. Full validation must read it.
        last_page = base + pages[-1]["start"]
        index.write_bytes(raw[:last_page] + b"?" + raw[last_page + 1:])
        run(*cmd, index, "get", "k000", out=b"v0\n")
        run(*cmd, index, "get-many", "k000", "k063", "k128", status=1,
            error=f"byte {last_page}: page checksum mismatch".encode())
        run(*cmd, index, "check", status=1, error=f"byte {last_page}: page checksum mismatch".encode())
        for damaged in (raw[:base + pages[0]["size"]], raw[:-1], raw + b"x",
                        raw[:64] + b"?" + raw[65:], raw[:base] + b"?" + raw[base + 1:]):
            index.write_bytes(damaged)
            run(*cmd, index, "get", "k000", status=1, error=b"invalid or unreadable snapshot")

    empty = root / "empty"
    empty.touch()
    run(app, empty, "snapshot", root / "empty.idx")
    run(app, root / "empty.idx", "check", out=b"0 keys\n")
    run(app, root / "empty.idx", "get-many", "x", "y", out=[None, None])
    with tempfile.TemporaryDirectory() as snapshots:
        check_snapshots(app, Path(snapshots))


if __name__ == "__main__":
    sections = {"batches": check_batches, "records": check_records,
                "replay": check_replay, "index": check_index}
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        app = root / "kv"
        run(cli, "build", source, app)
        for section in sys.argv[2:] or sections:
            if section == "journal":
                for check in (check_batches, check_records, check_replay):
                    check(root, app)
            else:
                sections[section](root, app)
