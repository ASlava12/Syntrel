"""Git is only invoked by explicit fetch. Everything else uses the pinned local snapshot."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
git = shutil.which("git")
if not git:
    sys.exit(77)


def run(*args, error=None, message=None, offline=False):
    env = os.environ.copy()
    if offline:
        env["PATH"] = "/no-git"
    p = subprocess.run([cli, *args], text=True, capture_output=True, timeout=40, env=env)
    assert p.returncode == (1 if error else 0), p
    assert (error in p.stderr if error else not p.stderr), p
    if message:
        assert message in p.stdout + p.stderr, p
    return p.stdout


with tempfile.TemporaryDirectory() as work:
    root = Path(work).resolve()
    repo = root / "library with spaces"
    app = root / "client"
    repo.mkdir()
    app.mkdir()
    env = {"PATH": os.environ["PATH"], "GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": os.devnull}

    def vcs(*args):
        return subprocess.check_output([git, "-C", repo, "-c", "user.name=fixture",
                                        "-c", "user.email=fixture@example.invalid", *args],
                                       env=env, text=True, timeout=20).strip()

    def commit():
        vcs("add", ".")
        vcs("commit", "-q", "-m", "fixture")
        return vcs("rev-parse", "HEAD")

    vcs("init", "--quiet", "--template=")
    library = repo / "package.nlpkg"
    library.write_text("#" * 65537 + "\npackage tools\nversion 1.0.0\nmodule data\n")
    (repo / "data.lang").write_text("""module data
from internal.calc import multiply
public function score(n: Int) -> Int:
    return multiply(n)
""")
    helper = repo / "internal" / "calc.lang"
    helper.parent.mkdir()
    helper.write_text("module internal.calc\npublic function multiply(n: Int) -> Int:\n    return n * 3\n")
    (repo / "README.md").write_text("non-source file must not be stored")
    first = commit()
    helper.write_text(helper.read_text().replace("* 3", "* 4"))
    second = commit()
    # The current worktree and default branch both differ from the selected commit.
    helper.write_text("uncommitted")
    manifest = app / "package.nlpkg"
    lock = app / "package.nlpkg.lock"
    store = app / "package.nlpkg.sources"
    main = app / "main.lang"
    main.write_text("""import data
val result = data.score(7)
console.write_line(f"{result}")?
""")
    opts = ["--package", manifest, main]
    pinned = ["--package", manifest, "--locked", main]
    url = "git+" + repo.as_uri()

    def configure(rev, remote=url, requirement="^1.0.0"):
        manifest.write_text(f"package client\nversion 0.1.0\ndependency tools {requirement} {remote}#{rev}\n")

    configure(first)
    run("check", *opts, error="E_FETCH", message="missing Git snapshot", offline=True)
    run("lock", manifest, error="E_FETCH")
    assert not store.exists() and not lock.exists()
    run("fetch", manifest, message="Updated Git sources")
    run("lock", manifest, offline=True)
    assert first in lock.read_text() and second not in lock.read_text()
    original = store.read_bytes()
    assert b"n * 3" in original and b"n * 4" not in original and b"non-source" not in original
    assert set(app.iterdir()) == {main, manifest, store, lock}
    stamp = store.stat().st_mtime_ns
    run("fetch", manifest, message="unchanged", offline=True)
    assert stamp == store.stat().st_mtime_ns
    run("lock", "--check", manifest, offline=True)
    assert run("start", *pinned, offline=True) == "21\n"
    assert run("start-jit", *pinned, offline=True) == "21\n"
    run("build", *pinned, store, error="E_IO")
    assert store.read_bytes() == original
    exe = root / "program"
    run("build", *pinned, exe)
    assert subprocess.check_output([exe], text=True, timeout=10) == "21\n"
    store.unlink()
    run("fetch", manifest)
    assert store.read_bytes() == original

    configure(second)
    run("fetch", manifest, error="E_LOCK")
    assert store.read_bytes() == original
    run("fetch", "--update", manifest)
    assert b"n * 3" not in store.read_bytes() and b"n * 4" in store.read_bytes()
    run("check", *pinned, error="E_LOCK")
    run("lock", manifest)
    assert run("start", *pinned) == "28\n"
    saved = store.read_bytes()
    for rev, remote in [("HEAD", url), ("0"*40, url), (first, "git+http://example.invalid/repo"),
                        (first, "git+https://user:pass@example.invalid/repo")]:
        configure(rev, remote)
        run("fetch", "--update", manifest, error="E_FETCH")
        assert store.read_bytes() == saved
    configure(first, requirement="2.0.0")
    run("fetch", "--update", manifest, error="E_PACKAGE")
    assert store.read_bytes() == saved

    # A Git manifest cannot borrow files from the user's workspace.
    library.write_text(library.read_text() + "dependency other 1.0.0 ../other/package.nlpkg\n")
    configure(commit())
    run("fetch", "--update", manifest, error="cannot import host paths")
    assert store.read_bytes() == saved
    helper.unlink()
    helper.symlink_to("../data.lang")
    configure(commit())
    run("fetch", "--update", manifest, error="ordinary Git files")
    assert store.read_bytes() == saved

    # A registry snapshot is independent of the package files in the tree.
    # Exercise both publication and offline reload past the old 4 MiB limit.
    (repo / "registry.nlindex").write_text("new-lang-registry 1\n#" + "x" * (4 * 1024**2) + "\n")
    catalog = app / "catalog.nlpkg"
    catalog.write_text(f"package client\nversion 0.1.0\nregistry {url}#{commit()}\n")
    run("fetch", catalog)
    run("lock", catalog, offline=True)

    configure(second)
    shutil.rmtree(repo)
    run("lock", "--check", catalog, offline=True)
    run("lock", "--check", manifest, offline=True)
    assert run("start", *pinned, offline=True) == "28\n"
    store.write_bytes(saved[:-1])
    run("check", *pinned, error="E_FETCH")
    run("fetch", manifest, error="E_FETCH")
    assert store.read_bytes() == saved[:-1]
    store.unlink()
    store.symlink_to(main)
    run("fetch", manifest, error="E_FETCH")
    assert not list(app.glob("*.tmp-*"))
