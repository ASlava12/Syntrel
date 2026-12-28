"""Cross-build conditional file updates and exercise them on Windows or Wine."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile
import threading


def build(cli, target, root):
    root.mkdir(parents=True, exist_ok=True)
    fixtures = Path(__file__).resolve().parent / "fixtures"
    for name, source, flags in (
        ("commit", fixtures / "portable_commit.lsyn", []),
        ("append", fixtures / "tcp_append.lsyn", ["--file-io-bytes", "8"]),
        ("replace", fixtures / "tcp_replace.lsyn", ["--file-io-bytes", "18", "--blob-bytes", "5"]),
        ("kv", fixtures.parents[2] / "examples/kv/src/main.lsyn", []),
    ):
        subprocess.run([cli, "build", "--target", target, *flags, source, root / (name + ".exe")], check=True)


def run(root, runner, work):
    def execute(name, *args, failure=None):
        p = subprocess.run([*runner, root / (name + ".exe"), *args], cwd=work, capture_output=True, timeout=90)
        if failure:
            assert p.returncode and failure in p.stderr, p
        else:
            assert p.returncode == 0 and not p.stderr, p
        return p.stdout

    log = work / "log"
    execute("commit", "данные.bin", "check")
    assert (work / "данные.bin").read_bytes() == b"new!"
    log.write_bytes(b"old")
    alias = work / "alias"
    os.link(log, alias)
    execute("commit", "log", "replace", failure=b"PermissionDenied")
    assert alias.read_bytes() == log.read_bytes() == b"old"
    alias.unlink()
    log.unlink()
    print("Conditional writes and hard links OK", flush=True)

    for name, result in (("append", b"abc\n"), ("replace", b"new\nnew!?")):
        for extra in (False, True):
            if name == "replace":
                log.write_bytes(b"old")
            if extra:
                execute(name, "extra", failure=b"file I/O byte budget exhausted")
            else:
                execute(name)
            assert log.read_bytes() == result
            log.unlink()
    print("Background commits and budgets OK", flush=True)

    for modes in (["create"] * 4, ["append", "replace"] * 2):
        children = []
        try:
            for mode in modes:
                children.append(subprocess.Popen([*runner, root / "commit.exe", "log", mode, "wait"],
                                                 cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                                 stderr=subprocess.PIPE))
            # Release all writers only after each process has finished starting.
            for p in children:
                timer = threading.Timer(90, p.kill)
                timer.start()
                try:
                    assert p.stdout.readline().strip() == b"ready"
                finally:
                    timer.cancel()
            for p in children:
                p.stdin.write(b"x")
                p.stdin.flush()
            results = [(p.communicate(timeout=90), p.returncode) for p in children]
            assert sorted(status for _, status in results) == [0, 3, 3, 3], results
            assert all(streams == (b"", b"") for streams, _ in results), results
            winner = modes[next(i for i, p in enumerate(children) if p.returncode == 0)]
            assert log.read_bytes() == {"create": b"old", "append": b"oldx", "replace": b"new"}[winner]
        finally:
            for p in children:
                if p.poll() is None:
                    p.kill()
                p.wait()
    print("Concurrent writers OK", flush=True)

    execute("kv", "store", "put", "city", "Казань")
    assert execute("kv", "store", "get", "city") == "Казань\n".encode()
    execute("kv", "store", "put", "city", "Омск")
    execute("kv", "store", "recover", "compact")
    assert execute("kv", "compact", "get", "city") == "Омск\n".encode()
    assert not list(work.glob(".syntrel-*"))
    print("KV journal and recovery OK", flush=True)


if __name__ == "__main__":
    if len(sys.argv) == 5 and sys.argv[1] == "build":
        build(sys.argv[2], sys.argv[3], Path(sys.argv[4]).resolve())
    elif len(sys.argv) >= 3 and sys.argv[1] == "run":
        with tempfile.TemporaryDirectory() as tmp:
            run(Path(sys.argv[2]).resolve(), sys.argv[3:], Path(tmp))
    else:
        sys.exit("windows_commit.py build <syntrel> <windows-ARCH> <dir> | run <dir> [wine]")
