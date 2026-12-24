"""Git source streaming, existing v1 stores and atomic replacement on write failure."""
import hashlib
import os
from pathlib import Path
import resource
import shutil
import signal
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
git = shutil.which("git")
if not git:
    sys.exit(77)
mib = 1024**2
env = dict(PATH=os.environ["PATH"], GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull)


def limited_write():
    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
    resource.setrlimit(resource.RLIMIT_FSIZE, (130 * mib, 130 * mib))


def run(*args, offline=False, error=None, limit=False):
    p = subprocess.run([cli, *args], env={"PATH": "/no-git"} if offline else env,
                       capture_output=True, timeout=90, preexec_fn=limited_write if limit else None)
    assert p.returncode == int(error is not None), (args, p.returncode, p.stderr[:500])
    assert (error in p.stderr if error else not p.stderr), (args, p.stderr[:500])
    return p.stdout


def digest(data):
    return hashlib.sha256(data).hexdigest().upper().encode()


with tempfile.TemporaryDirectory() as work:
    root = Path(work).resolve()
    repo = root / "repo"
    repo.mkdir()

    def vcs(*args, data=None):
        return subprocess.check_output([git, "-C", repo, "-c", "user.name=fixture",
                                        "-c", "user.email=fixture@example.invalid", *args],
                                       input=data, timeout=60, env=env).strip()

    vcs("init", "--quiet", "--template=")
    manifest = root / "package.nlpkg"
    store = root / "package.nlpkg.sources"
    main = root / "main.lang"
    main.write_text("from data import read\nfunction value() -> Int:\n    return read()\n")
    library = b"package tools\nversion 1.0.0\nmodule data\n"
    source = b"public function read() -> Int:\n    return 17\n"
    # Read a store produced independently of the compiler, with more
    # snapshots than the former limit. Keep it intact on failed fetch.
    magic = b"new-lang-sources 1\n"
    old = bytearray()
    for i in range(257):
        spec = "git+" + repo.as_uri() + f"#{i:040x}"
        old += digest(spec.encode()) + b"\n"
        for name, payload in [(b"data.lang", source), (b"package.nlpkg", library)]:
            old += name + b" " + str(len(payload)).encode() + b"\n" + payload + b"\n"
        old += b"\n"
    previous = magic + digest(old) + b"\n" + old
    store.write_bytes(previous)

    def use(spec):
        manifest.write_text(f"package client\nversion 1.0.0\ndependency tools 1.0.0 {spec}\n")

    use(spec)
    assert run("run", "--package", manifest, main, "value", offline=True) == b"17\n"

    # One large unused blob, shared binary blobs, empty files, and a tree
    # whose non-source records alone exceed the former 4 MiB listing cap.
    big = repo / "unused.lang"
    block = b"#" + b"x" * (mib - 2) + b"\n"
    with big.open("wb") as stream:
        for _ in range(129):
            stream.write(block)
    large = vcs("hash-object", "-w", "unused.lang")
    big.unlink()

    def blob(data):
        return vcs("hash-object", "-w", "--stdin", data=data)

    shared = blob(b"\x00\nab" * 256)
    empty = blob(b"")
    files = {b"package.nlpkg": blob(library), b"data.lang": blob(source),
             b"unused.lang": large, b"empty.lang": empty}
    files.update({f"part{i}.lang".encode(): shared for i in range(4097)})
    files.update({f"ignore{i}".encode() + b"x" * 205: empty for i in range(16384)})
    tree = vcs("mktree", data=b"".join(b"100644 blob " + oid + b"\t" + path + b"\n"
                                       for path, oid in sorted(files.items())))
    commit = vcs("commit-tree", tree, "-m", "large fixture")
    vcs("update-ref", "HEAD", commit)
    spec = "git+" + repo.as_uri() + "#" + commit.decode()
    use(spec)
    # The private spool fits. Writing the expanded v1 file must fail.
    run("fetch", manifest, error=b"cannot write Git source store", limit=True)
    assert store.read_bytes() == previous and not list(root.glob("*.tmp-*"))
    run("fetch", manifest)
    assert store.stat().st_size > 133 * mib
    stamp = store.stat().st_mtime_ns
    with store.open("rb") as stream:
        assert stream.readline() == magic
        expected = stream.readline().strip()
        h = hashlib.sha256()
        while chunk := stream.read(mib):
            h.update(chunk)
        assert h.hexdigest().upper().encode() == expected
    shutil.rmtree(repo)
    run("fetch", manifest, offline=True)
    assert stamp == store.stat().st_mtime_ns
    run("lock", manifest, offline=True)
    assert run("jit", "--package", manifest, "--locked", main, "value", offline=True) == b"17\n"
    with store.open("r+b") as stream:
        stream.seek(129 * mib)
        stream.write(b"!")
    run("check", "--package", manifest, main, offline=True, error=b"damaged source store")
