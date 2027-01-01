"""Loopback KV integration tests. Only the test driver uses Python."""
import concurrent.futures
import contextlib
import fcntl
import os
import resource
import json
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import tempfile

from bench_blocks import fixture


@contextlib.contextmanager
def serve(app, db, mode=None, file_limit=None, framed=False, *, usage=None, with_pid=False):
    cmd = [app] if mode is None else [app, mode, Path(__file__).resolve().parent / "src/main.lsyn"]
    def limit_file():
        resource.setrlimit(resource.RLIMIT_FSIZE, (file_limit, file_limit))

    with subprocess.Popen([*cmd, db, "serve-framed" if framed else "serve"], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          preexec_fn=limit_file if file_limit is not None else None) as child:
        try:
            assert select.select([child.stdout], [], [], 30)[0], "no startup address"
            line = child.stdout.readline()
            assert line.startswith(b"127.0.0.1:"), (line, child.poll())
            addr = ("127.0.0.1", int(line.split(b":")[1]))
            yield (addr, child.pid) if with_pid else addr
            assert child.poll() is None
        finally:
            child.kill()
            if usage is not None and child.returncode is None:
                # Reap this server only. RUSAGE_CHILDREN includes other epochs and check.
                _, status, stats = os.wait4(child.pid, 0)
                child.returncode = os.waitstatus_to_exitcode(status)
                usage.update(max_rss_bytes=stats.ru_maxrss * (1 if sys.platform == "darwin" else 1024),
                             user_s=stats.ru_utime, system_s=stats.ru_stime)
                if child.returncode != -signal.SIGKILL:
                    raise RuntimeError(f"unexpected KV exit: {child.returncode}")
            else:
                child.wait()
            assert not (err := child.stderr.read()), err


@contextlib.contextmanager
def connect(addr):
    with socket.create_connection(addr, timeout=5) as conn, conn.makefile("rb") as reader:
        yield conn, reader


def frame(**fields):
    return json.dumps(fields, ensure_ascii=False).encode() + b"\n"


def request(client, **fields):
    conn, reader = client
    conn.sendall(frame(**fields))
    return json.loads(reader.readline())


def check_framed(app, db, mode=None):
    def prefix(size):
        return b"KV1" + size.to_bytes(4, "big")

    def packet(**fields):
        data = json.dumps(fields, ensure_ascii=False, indent=2).encode()
        return prefix(len(data)) + data

    def reply(reader):
        header = reader.read(7)
        assert len(header) == 7 and header.startswith(b"KV1"), header
        size = int.from_bytes(header[3:], "big")
        assert size <= 8388608
        return json.loads(reader.read(size))

    with serve(app, db, mode, framed=True) as addr:
        with connect(addr) as (conn, reader):
            put = packet(op="put", key="k", value="KV1\n雪")
            get = packet(op="get", key="k")
            conn.sendall(put[:2])
            assert not select.select([conn], [], [], 0.03)[0]
            conn.sendall(put[2:-1])
            assert not select.select([conn], [], [], 0.03)[0]
            conn.sendall(put[-1:] + get + get)
            assert reply(reader) == {"ok": True}
            for _ in range(2):
                assert reply(reader) == {"value": "KV1\n雪"}
            conn.sendall(get * 32 + get[:5])
            for _ in range(32):
                assert reply(reader) == {"value": "KV1\n雪"}
            with connect(addr) as (other, second):
                other.sendall(packet(op="get", key="missing"))
                assert reply(second) == {"value": None}
            conn.sendall(get[5:])
            assert reply(reader) == {"value": "KV1\n雪"}
            if mode is None:
                for size in (65535, 65536, 1048575):
                    payload = b'{"op":"get","key":"missing"}'.ljust(size)
                    conn.sendall(prefix(size) + payload)
                    assert reply(reader) == {"value": None}
        with connect(addr) as (conn, reader):
            conn.sendall(b"KV2")
            assert reply(reader) == {"error": "invalid"}
            assert reader.read(1) == b""
        for data, error in [(b"BAD" + prefix(0)[3:], "invalid"), (prefix(0), "invalid"),
                            (prefix(1048576), "too-large"), (prefix(4294967295), "too-large"), (prefix(2) + b"xx", "invalid")]:
            with connect(addr) as (conn, reader):
                conn.sendall(data + packet(op="delete", key="k"))
                assert reply(reader) == {"error": error}
                assert reader.read(1) == b""
    with serve(app, db, mode) as addr, connect(addr) as client:
        assert request(client, op="get", key="k") == {"value": "KV1\n雪"}


def failed_append(app, db):
    # The file runtime checks RLIMIT_FSIZE before writing. A failed
    # completion must leave the published index unchanged and reusable.
    db.touch()
    with serve(app, db, file_limit=256) as addr, connect(addr) as client:
        assert request(client, op="put", key="k", value="old") == {"ok": True}
        before = db.read_bytes()
        assert request(client, op="put", key="k", value="!" * 257) == {"error": "check-journal"}
        assert db.read_bytes() == before
        assert request(client, op="get", key="k") == {"value": "old"}
        assert request(client, op="put", key="k", value="new") == {"ok": True}
    assert subprocess.check_output([app, db, "get", "k"]) == b"new\n"


def blocked_append(app, db):
    # Hold the same advisory lock as an independent CLI writer. Only the
    # committed value is visible while the append is waiting for the lock.
    subprocess.run([app, db, "put", "a", "old"], check=True)
    with serve(app, db) as addr, connect(addr) as writer, connect(addr) as probe, contextlib.ExitStack() as stack:
        peers = [stack.enter_context(connect(addr)) for _ in range(12)]
        with db.open("rb") as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            writer[0].sendall(frame(op="put", key="a", value="new"))
            assert not select.select([writer[0]], [], [], 0.1)[0]
            assert request(probe, op="get", key="a") == {"value": "old"}
            for i, (conn, _) in enumerate(peers):
                conn.sendall(frame(op="put", key=str(i), value=str(i)))
                conn.sendall(frame(op="get", key=str(i)))
            assert request(probe, op="get", key="a") == {"value": "old"}
            assert not select.select([conn for conn, _ in peers], [], [], 0.05)[0]
        assert json.loads(writer[1].readline()) == {"ok": True}
        for i, (_, reader) in enumerate(peers):
            assert json.loads(reader.readline()) == {"ok": True}
            assert json.loads(reader.readline()) == {"value": str(i)}
        assert request(probe, op="get", key="a") == {"value": "new"}

        # A concurrent writer wins the size guard. Never retry a stale
        # operation automatically, and keep the peer usable after conflict.
        other = db.with_name("other")
        other.write_bytes(db.read_bytes())
        subprocess.run([app, other, "put", "a", "external"], check=True)
        with db.open("ab") as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            writer[0].sendall(frame(op="put", key="a", value="stale"))
            assert not select.select([writer[0]], [], [], 0.1)[0]
            assert request(probe, op="get", key="a") == {"value": "new"}
            held.write(other.read_bytes()[held.tell():])
            held.flush()
            os.fsync(held.fileno())
        assert json.loads(writer[1].readline()) == {"error": "conflict"}
        assert request(writer, op="get", key="a") == {"value": "external"}
        assert db.read_bytes() == other.read_bytes()


def blocked_rotation(app, db):
    initial = fixture(128)
    db.write_bytes(initial)
    with serve(app, db) as addr, connect(addr) as writer, connect(addr) as probe:
        # The next put must rotate. Keep the existing inode locked until a
        # different peer observes the old generation, then race a replacement.
        with db.open("rb") as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            writer[0].sendall(frame(op="put", key="lost", value="never"))
            assert not select.select([writer[0]], [], [], 0.1)[0]
            assert request(probe, op="get", key="lost") == {"value": None}
            replacement = db.with_name("race")
            initial = (initial[:64].splitlines()[0] + b":4\n").ljust(64) + initial[64:]
            replacement.write_bytes(initial)
            replacement.replace(db)
        assert json.loads(writer[1].readline()) == {"error": "conflict"}
        assert db.read_bytes() == initial

        with db.open("rb") as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            writer[0].sendall(frame(op="batch", changes=[dict(op="put", key="new", value="ok"),
                                                         dict(op="delete", key="k00001")]))
            assert not select.select([writer[0]], [], [], 0.1)[0]
            assert request(probe, op="get-many", keys=["new", "k00001"]) == {"values": [None, "x" * 480]}
            writer[0].sendall(frame(op="put", key="later", value="next"))
            assert request(probe, op="get", key="later") == {"value": None}
            assert held.read() == initial
        for _ in range(2):
            assert json.loads(writer[1].readline()) == {"ok": True}
        assert request(probe, op="get-many", keys=["new", "lost", "k00001", "later"]) == {
            "values": ["ok", None, None, "next"]}
        data = db.read_bytes()
        assert data[:64].splitlines()[0].endswith(b":p:5")
        tail = data.split(b"KVC1-END\n", 1)[1]
        assert json.loads(tail.split(b"\t", 1)[1]) == dict(seq=1, op="put", key="later", value="next")
    assert json.loads(subprocess.check_output([app, db, "get-many", "new", "lost", "k00001", "later"])) == [
        "ok", None, None, "next"]


def rotation_ranges(app, small, db):
    initial = fixture(2048)
    db.write_bytes(initial)
    subprocess.run([app, db, "put", "k00001", "new"], check=True)
    reference = db.read_bytes()
    assert len(reference) > 1_000_000
    for exe in (app, small):
        db.write_bytes(initial)
        with serve(exe, db) as addr, connect(addr) as client:
            assert request(client, op="put", key="k00001", value="new") == {"ok": True}
            assert request(client, op="get", key="k02047") == {"value": "x" * 480}
        assert db.read_bytes() == reference

    # A bad last page must invalidate even an otherwise complete draft.
    db.write_bytes(initial)
    with serve(app, db) as addr, connect(addr) as client:
        end = initial.index(b"KVC1-END\n")
        with db.open("r+b") as output:
            output.seek(end - 1)
            output.write(b"!")
        bad = db.read_bytes()
        assert request(client, op="put", key="k00001", value="new") == {"error": "unavailable"}
        assert request(client, op="get", key="k02047") == {"error": "unavailable"}
        assert db.read_bytes() == bad


def torn_batch(app, root):
    db = root / "torn"
    db.write_bytes(fixture(128))
    with serve(app, db) as addr, connect(addr) as client:
        assert request(client, op="put", key="stable", value="old") == {"ok": True}
        before = db.read_bytes()
        changes = [dict(op="put", key="stable", value="雪"), dict(op="put", key="new", value="v")]
        assert request(client, op="batch", changes=changes) == {"ok": True}
    row = db.read_bytes()[len(before):]
    assert row.endswith(b"\n") and b"\tB1:" in row
    # Include an incomplete UTF-8 scalar and complete JSON without its LF.
    for cut in (1, row.index(b"B1:") + 3, row.index("雪".encode()) + 1, len(row) - 1):
        damaged = before + row[:cut]
        db.write_bytes(damaged)
        result = subprocess.run([app, db, "check"], capture_output=True, timeout=10)
        assert result.returncode == 4 and f"incomplete record at byte {len(before)}".encode() in result.stderr
        recovered = root / f"clean-{cut}"
        subprocess.run([app, db, "recover", recovered], check=True, timeout=10)
        assert db.read_bytes() == damaged
        output = subprocess.check_output([app, recovered, "get-many", "stable", "new", "k00000"], timeout=10)
        assert json.loads(output) == ["old", None, "512"]


def interrupted_pipeline(app, root):
    # Start two rows before rotation. Keep the socket open through SIGKILL:
    # the peer can have submitted work whose reply we have not read yet.
    initial = fixture(128).rsplit(b"\n", 3)[0] + b"\n"
    keys = [f"pair-{i}-{side}" for i in range(64) for side in range(2)]
    values = [f"v{i}雪" for i in range(len(keys))]
    frames = [frame(op="batch", changes=[dict(op="put", key=keys[j], value=values[j])
                                         for j in (i, i + 1)]) for i in range(0, len(keys), 2)]
    for ack in (1, 2, 3, 32):
        db = root / f"interrupted-{ack}"
        db.write_bytes(initial)
        with contextlib.ExitStack() as peers:
            with serve(app, db) as addr:
                conn, reader = peers.enter_context(connect(addr))
                conn.sendall(b"".join(frames))
                for _ in range(ack):
                    assert json.loads(reader.readline()) == {"ok": True}
        result = subprocess.run([app, db, "check"], capture_output=True, timeout=10)
        if result.returncode == 4:
            assert b"incomplete record" in result.stderr
            recovered = root / f"recovered-{ack}"
            subprocess.run([app, db, "recover", recovered], check=True, timeout=10)
            db = recovered
        else:
            assert result.returncode == 0, result.stderr
        with serve(app, db) as addr, connect(addr) as client:
            response = request(client, op="get-many", keys=keys + ["k00000", "k00127"])
            actual = response["values"][:-2]
            assert response["values"][-2:] == ["510", "x" * 480]
            # Every confirmed batch survived. Extra complete batches are
            # legal, but holes, reordered writes and half a batch are not.
            count = sum(value is not None for value in actual)
            assert count >= 2 * ack and count % 2 == 0, (ack, count)
            assert actual == values[:count] + [None] * (len(keys) - count), (ack, actual)
            assert request(client, op="put", key="again", value="yes") == {"ok": True}


def check(app, db):
    ok = {"ok": True}
    invalid = {"error": "invalid"}
    with serve(app, db) as addr, connect(addr) as slow, connect(addr) as client:
        value = "雪\nλ"
        data = frame(op="put", key="", value=value)
        pos = data.index("雪".encode()) + 1
        slow[0].sendall(data[:pos])
        assert request(client, op="get", key="") == {"value": None}
        slow[0].sendall(data[pos:] + frame(op="get", key="") * 3)
        assert json.loads(slow[1].readline()) == ok
        for _ in range(3):
            assert json.loads(slow[1].readline()) == {"value": value}
        changes = [dict(op="put", key="a", value=""), dict(op="delete", key="absent")]
        assert request(client, op="batch", changes=changes) == invalid
        assert request(client, op="get", key="a") == {"value": None}
        changes[1]["key"] = ""
        assert request(client, op="batch", changes=changes) == ok
        assert request(client, op="get-many", keys=["a", "", "a"]) == {"values": ["", None, ""]}
        assert request(client, op="delete", key="a") == ok
        assert request(client, op="delete", key="a") == invalid
        with connect(addr) as (conn, reader):
            conn.sendall(b'{"op":"get","key":"a","extra":0}\n' + frame(op="put", key="a", value="bad"))
            assert json.loads(reader.readline()) == invalid and not reader.readline()
        with connect(addr) as (conn, reader):
            conn.sendall(b"x" * 1048576)
            assert json.loads(reader.readline()) == {"error": "too-large"}
        assert request(client, op="put", key="large", value="X" * 65536) == ok
        assert request(client, op="get-many", keys=["large"] * 128) == {"error": "too-large"}
        assert request(client, op="delete", key="large") == ok
        subprocess.run([app, db, "put", "other", "cli"], check=True)
        assert request(client, op="get", key="other") == {"value": "cli"}

        def write(i):
            with connect(addr) as pair:
                assert request(pair, op="put", key=str(i), value=str(i)) == ok

        with concurrent.futures.ThreadPoolExecutor(8) as pool:
            list(pool.map(write, range(64)))
    keys = list(map(str, range(64)))
    with serve(app, db) as addr, connect(addr) as client:
        assert request(client, op="get-many", keys=keys + ["a"]) == {"values": keys + [None]}
        with db.open("ab") as out:
            out.write(b"partial")
        assert request(client, op="put", key="a", value="bad") == {"error": "unavailable"}
    assert db.read_bytes().endswith(b"partial")
    for data in (db.read_bytes(), b"broken\n", b"KVI1:bad"):
        db.write_bytes(data)
        result = subprocess.run([app, db, "serve"], capture_output=True, timeout=5)
        assert result.returncode == 1 and not result.stdout and db.read_bytes() == data

    # Same size and trailing LF, but an independent checkpoint header.
    def checkpoint(name, value):
        src = db.with_name(name)
        dest = db.with_name(name + ".idx")
        subprocess.run([app, src, "put", "a", value], check=True)
        subprocess.run([app, src, "checkpoint", dest], check=True)
        return dest

    first = checkpoint("one", "1")
    second = checkpoint("two", "2")
    assert first.stat().st_size == second.stat().st_size
    with serve(app, first) as addr, connect(addr) as client:
        assert request(client, op="get", key="a") == {"value": "1"}
        second.replace(first)
        assert request(client, op="get", key="a") == {"value": "2"}

    db.write_bytes(fixture(128))
    before = db.read_bytes()[:64]
    with serve(app, db) as addr, connect(addr) as client:
        assert request(client, op="get", key="k00000") == {"value": "512"}
        assert request(client, op="put", key="new", value="rotated") == ok
        assert db.read_bytes()[:64] != before
        assert request(client, op="get", key="new") == {"value": "rotated"}
        assert request(client, op="delete", key="k00000") == ok
    out = subprocess.check_output([app, db, "get-many", "new", "k00000"])
    assert json.loads(out) == ["rotated", None]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        app = Path(work) / "kv"
        subprocess.run([sys.argv[1], "build", "-O2", Path(__file__).parent.resolve(), app], check=True)
        small = Path(work) / "small"
        subprocess.run([sys.argv[1], "build", "--blob-bytes", "65536", Path(__file__).parent.resolve(), small],
                       check=True)
        rotation_ranges(app, small, Path(work) / "ranges")
        failed_append(app, Path(work) / "limited")
        blocked_append(app, Path(work) / "locked")
        blocked_rotation(app, Path(work) / "rotation")
        torn_batch(app, Path(work))
        interrupted_pipeline(app, Path(work))
        subprocess.run([sys.executable, "-B", Path(__file__).with_name("soak_service.py"), app,
                        "--rounds", "128", "--restarts", "2", "--interrupt"], check=True, timeout=30)
        subprocess.run([sys.executable, "-B", Path(__file__).with_name("soak_pressure.py"), app,
                        "--rounds", "34", "--hold-ms", "20"], check=True, timeout=30)
        check(app, Path(work) / "journal")
        check_framed(app, Path(work) / "binary")
        for mode in ("start", "start-jit"):
            check_framed(sys.argv[1], Path(work) / ("binary-" + mode), mode)
            with serve(sys.argv[1], Path(work) / mode, mode) as addr, connect(addr) as client:
                assert request(client, op="put", key="a", value="text") == {"ok": True}
                assert request(client, op="get", key="a") == {"value": "text"}
