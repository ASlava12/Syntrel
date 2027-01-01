"""Inject errors after a partial regular-file write without filling a disk."""
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    for existing in (True, False):
        for fault in ("cancel-before", "cancel-write", "cancel-retry", "cancel-sync",
                      "full", "quota", "io", "zero", "short", "stall",
                      "sync-ok", "sync-full", "sync-quota", "sync-io", "sync-stall"):
            target = root / "report"
            if existing:
                target.write_bytes(b"prior contents")
            old = target.stat().st_ino if existing else None
            result = subprocess.run([sys.argv[1], fault, target], timeout=5)
            assert result.returncode == (124 if fault in ("stall", "sync-stall") else 0), (fault, result)
            if fault in ("short", "sync-ok"):
                assert target.read_bytes() == b"new\0bytes"
            elif existing:
                assert target.read_bytes() == b"prior contents" and target.stat().st_ino == old
            else:
                assert not target.exists()
            if fault.startswith("cancel-"):
                assert set(root.iterdir()) == ({target} if existing else set())
                subprocess.run([sys.argv[1], "short", target], timeout=5, check=True)
                assert target.read_bytes() == b"new\0bytes"
            if target.exists():
                target.unlink()
            assert not list(root.iterdir()), (fault, list(root.iterdir()))


def interrupt(action, existing):
    # Rendezvous after a real three-byte prefix. The writer holds an open fd.
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        target = root / "report"
        if existing:
            target.write_bytes(b"old")
        with subprocess.Popen([sys.argv[1], "pause", target], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE) as child:
            try:
                assert select.select([child.stdout], [], [], 5)[0]
                assert child.stdout.read(1) == b"!"
                stage, = root.glob(".syntrel-write-*")
                data = stage / "data"
                assert data.read_bytes() == b"new"
                if action == "kill":
                    child.kill()
                    assert child.wait(timeout=5) == -signal.SIGKILL
                    assert data.read_bytes() == b"new"
                    # A subsequent write may only clean up its own entries.
                    other = root / "other"
                    subprocess.run([sys.argv[1], "short", other], timeout=5, check=True)
                    assert data.read_bytes() == b"new"
                elif action == "residue":
                    extra = stage / "extra"
                    extra.write_bytes(b"unrelated")
                    child.communicate(b"c", timeout=5)
                    assert child.returncode == 40
                    assert target.read_bytes() == b"new\0bytes"
                    assert not data.exists() and extra.read_bytes() == b"unrelated"
                    return
                elif action == "folder":
                    moved = root / "moved"
                    stage.rename(moved)
                    stage.mkdir()
                    child.communicate(b"c", timeout=5)
                    assert child.returncode == 41
                    assert stage.is_dir() and not list(moved.iterdir())
                else:
                    data.rename(root / "preserved")
                    other = root / "other"
                    other.write_bytes(b"unrelated")
                    if action == "symlink":
                        data.symlink_to(other)
                    else:
                        data.write_bytes(b"unrelated")
                    cmd, status = {"cancel": (b"e", 42), "deadline": (b"d", 124)}.get(action, (b"c", 41))
                    child.communicate(cmd, timeout=5)
                    assert child.returncode == status, (action, child.returncode)
                    assert data.read_bytes() == other.read_bytes() == b"unrelated"
                    assert data.is_symlink() == (action == "symlink")
                if existing:
                    assert target.read_bytes() == b"old"
                else:
                    assert not target.exists() and not target.is_symlink()
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait()


for case in ("kill", "residue", "folder", "replace", "symlink", "cancel", "deadline"):
    for existing in (True, False):
        interrupt(case, existing)


def overlapping_writers(command, status):
    # A later publication by a different invocation must survive failure
    # of the earlier writer, including cleanup from the deadline thread.
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        path = root / "report"
        path.write_bytes(b"old")
        with subprocess.Popen([sys.argv[1], "pause", path], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE) as early:
            try:
                assert select.select([early.stdout], [], [], 5)[0]
                assert early.stdout.read(1) == b"!"
                stage, = root.glob(".syntrel-write-*")
                subprocess.run([sys.argv[1], "short", path], check=True, timeout=5)
                assert path.read_bytes() == b"new\0bytes"
                published = path.stat().st_ino
                assert (stage / "data").read_bytes() == b"new"
                early.communicate(command, timeout=5)
                assert early.returncode == status
                assert path.read_bytes() == b"new\0bytes"
                assert (path.stat().st_ino == published) == (status != 0)
                assert list(root.iterdir()) == [path]
            finally:
                if early.poll() is None:
                    early.kill()
                    early.wait()


for command, status in ((b"c", 0), (b"e", 42), (b"d", 124)):
    overlapping_writers(command, status)
