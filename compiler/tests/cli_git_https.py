"""Exercise Git's smart HTTPS transport with temporary loopback-only credentials."""
import base64
from email.parser import BytesHeaderParser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tempfile
import threading
from urllib.parse import urlsplit

cli = Path(sys.argv[1]).resolve()
git = shutil.which("git")
openssl = shutil.which("openssl")
if not git or not openssl:
    sys.exit(77)

env = dict(PATH=os.environ["PATH"], GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull)
token = "fixture-password-265"
auth = "Basic " + base64.b64encode(("reader:" + token).encode()).decode()
requests = []


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        url = urlsplit(self.path)
        authorized = self.headers.get("Authorization") == auth
        requests.append((url.path, authorized))
        if url.path.startswith("/redirect.git/"):
            self.send_response(302)
            self.send_header("Location", self.path.replace("redirect.git", "public.git"))
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if url.path.startswith("/private.git/") and not authorized:
            self.send_response(401)
            self.send_header("WWW-Authenticate", 'Basic realm="fixture"')
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        size = self.headers.get("Content-Length", "0")
        cgi = dict(env, GIT_PROJECT_ROOT=str(repos), GIT_HTTP_EXPORT_ALL="1",
                   PATH_INFO=url.path, QUERY_STRING=url.query, REQUEST_METHOD=self.command,
                   CONTENT_TYPE=self.headers.get("Content-Type", ""), CONTENT_LENGTH=size,
                   REMOTE_ADDR="127.0.0.1", GIT_PROTOCOL=self.headers.get("Git-Protocol", ""))
        response = subprocess.check_output([git, "http-backend"], env=cgi, timeout=15,
                                           input=self.rfile.read(int(size)))
        raw, body = response.split(b"\r\n\r\n", 1)
        headers = BytesHeaderParser().parsebytes(raw)
        self.send_response(int(headers.get("Status", "200").split()[0]))
        for key, value in headers.items():
            if key.lower() != "status":
                self.send_header(key, value)
        # GnuTLS clients must be able to distinguish the complete body
        # from a response interrupted by the test server closing its socket.
        if "Content-Length" not in headers:
            self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    do_POST = do_GET


with tempfile.TemporaryDirectory() as work:
    root = Path(work).resolve()
    repos = root / "repos"
    repo = repos / "private.git"
    repo.mkdir(parents=True)

    def vcs(*args):
        return subprocess.check_output([git, "-C", repo, "-c", "user.name=fixture",
                                        "-c", "user.email=fixture@example.invalid", *args],
                                       env=env, text=True, timeout=15).strip()

    vcs("init", "--quiet", "--template=")
    (repo / "package.nlpkg").write_text("package tools\nversion 1.0.0\nmodule data\n")
    (repo / "data.lang").write_text("module data\npublic function score() -> Int:\n    return 42\n")
    vcs("add", ".")
    vcs("commit", "-q", "-m", "fixture")
    commit = vcs("rev-parse", "HEAD")
    shutil.copytree(repo, repos / "public.git")

    def cert(*args):
        subprocess.run([openssl, *args], cwd=root, check=True, capture_output=True, timeout=20)

    (root / "ca.cnf").write_text("[req]\ndistinguished_name=dn\nx509_extensions=ca\n[dn]\n"
                                 "[ca]\nbasicConstraints=critical,CA:TRUE\nkeyUsage=keyCertSign\n")
    cert("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1", "-config", "ca.cnf",
         "-keyout", "ca.key", "-out", "ca.pem", "-subj", "/CN=Temporary Test CA")
    cert("req", "-new", "-newkey", "rsa:2048", "-nodes", "-keyout", "server.key",
         "-out", "server.csr", "-subj", "/CN=localhost")
    (root / "ext").write_text("subjectAltName=IP:127.0.0.1\nbasicConstraints=CA:FALSE\n"
                              "extendedKeyUsage=serverAuth\nkeyUsage=digitalSignature,keyEncipherment\n")
    cert("x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key",
         "-CAcreateserial", "-days", "1", "-extfile", "ext", "-out", "server.pem")
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(root / "server.pem", root / "server.key")
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    server.socket = context.wrap_socket(server.socket, server_side=True)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    host = f"127.0.0.1:{server.server_port}"
    public, private, redirect = [f"https://{host}/{name}.git" for name in ("public", "private", "redirect")]
    helper = root / "reader's $helper"
    log = root / "calls"
    helper.write_text(f"""#!{sys.executable}
import sys
with open({str(log)!r}, 'a') as f:
    print(sys.argv[1], file=f)
fields = set(sys.stdin.read().splitlines())
assert {{"protocol=https", "host={host}", "path=private.git"}} <= fields
print("username=reader")
print("password={token}")
""")
    helper.chmod(0o700)
    trust = ["--ca-file", "ca.pem"]
    credentials = ["--credential-helper", private, helper]

    def run(*args, error=False):
        result = subprocess.run([cli, *args, "package.nlpkg"], capture_output=True,
                                text=True, cwd=root, timeout=25)
        assert token not in result.stdout + result.stderr
        assert result.returncode == int(error), result
        if error:
            assert "E_FETCH" in result.stderr, result

    def select(url):
        (root / "package.nlpkg").write_text(
            f"package client\nversion 0.1.0\ndependency tools ^1.0.0 git+{url}#{commit}\n")

    store = root / "package.nlpkg.sources"
    try:
        select(public)
        run("fetch", *trust, "--credential-helper", private, helper.name, error=True)
        run("fetch", *trust, "--credential-helper", private + "#invalid", helper, error=True)
        run("fetch", "--ca-file", "missing.pem", error=True)
        run("fetch", error=True)
        assert not requests
        run("fetch", *trust)
        previous = store.read_bytes()
        select(redirect)
        run("fetch", *trust, error=True)
        select(private)
        run("fetch", *trust, error=True)
        run("fetch", *trust, "--credential-helper", public, helper, error=True)
        assert not log.exists() and store.read_bytes() == previous
        broken = root / "failed-helper"
        broken.write_text(f"#!/bin/sh\necho {token} >&2\nexit 1\n")
        broken.chmod(0o700)
        run("fetch", *trust, "--credential-helper", private, broken, error=True)
        assert store.read_bytes() == previous
        run("fetch", *trust, *credentials)
        assert set(log.read_text().splitlines()) == {"get"}
        assert any(path == "/private.git/git-upload-pack" and ok for path, ok in requests)
        assert all(not ok or path.startswith("/private.git/") for path, ok in requests)

        # A registry and its releases are separate Git repositories. The latest
        # tools version conflicts with the exact dependency of the wrapper.
        repo = repos / "public.git"
        (repo / "package.nlpkg").write_text("package tools\nversion 1.1.0\nmodule data\n")
        (repo / "data.lang").write_text("module data\npublic function score() -> Int:\n    return 99\n")
        vcs("commit", "-qam", "newer")
        newer = vcs("rev-parse", "HEAD")
        (repo / "package.nlpkg").write_text("package wrapper\nversion 2.0.0\nmodule service\n"
                                            "dependency tools 1.0.0 registry\n")
        (repo / "data.lang").unlink()
        (repo / "service.lang").write_text("module service\nimport data\n"
                                          "public function value() -> Int:\n    return data.score()\n")
        vcs("add", ".")
        vcs("commit", "-qm", "wrapper")
        wrapper = vcs("rev-parse", "HEAD")
        (repo / "package.nlpkg").write_text("package wrapper\nversion 3.0.0\nmodule service\n"
                                            "dependency tools 1.0.0 registry\n")
        vcs("commit", "-qam", "wrapper 3")
        wrapper3 = vcs("rev-parse", "HEAD")
        (repo / "package.nlpkg").write_text("package wrapper\nversion 3.1.0\nmodule missing\n")
        vcs("commit", "-qam", "missing public module")
        broken_release = vcs("rev-parse", "HEAD")
        # A second public module must be checked even when the first never imports it.
        (repo / "package.nlpkg").write_text("package wrapper\nversion 3.2.0\nmodule service\n"
                                            "module zextra\ndependency tools 1.0.0 registry\n")
        extra = repo / "zextra.lang"

        def candidate(body):
            extra.write_text("module zextra\n" + body)
            vcs("add", ".")
            vcs("commit", "-qm", "candidate")
            return vcs("rev-parse", "HEAD")

        wrong_type = candidate('public function answer() -> Int:\n    return "bad"\n')
        unresolved = candidate("import absent\npublic function answer() -> Int:\n    return absent.value()\n")
        private_only = candidate("function answer() -> Int:\n    return 0\n")
        correct = candidate("public function answer() -> Int:\n    return 42\n"
                            "public function keep[T](item: T) -> T:\n    return item\n")
        repo = repos / "index.git"
        repo.mkdir()
        vcs("init", "--quiet", "--template=")
        app = root / "consumer"
        app.mkdir()
        index = repo / "registry.nlindex"
        manifest = app / "package.nlpkg"
        snapshot = app / "package.nlpkg.sources"
        lock = app / "package.nlpkg.lock"
        main = app / "main.lang"
        main.write_text('import service\nconsole.write_line(f"{service.value()}")?\n')

        def publish(entries):
            index.write_text("new-lang-registry 1\n" + entries)
            vcs("add", ".")
            vcs("commit", "-qm", "index")
            revision = vcs("rev-parse", "HEAD")
            manifest.write_text(f"package client\nversion 1.0.0\nregistry git+https://{host}/index.git#{revision}\n"
                                "dependency tools ^1.0.0 registry\ndependency wrapper ^2.0.0 registry\n")

        def client(*args, error=None):
            p = subprocess.run([cli, *args, manifest], cwd=root, text=True, capture_output=True, timeout=30)
            assert p.returncode == (1 if error else 0), p
            if error:
                assert error in p.stderr, p

        entries = (f"tools 1.0.0 git+{private}#{commit}\ntools 1.1.0 git+{public}#{newer}\n"
                   f"wrapper 2.0.0 git+{public}#{wrapper}\n")
        # Prepare a local registry from the remote manifests without pushing.
        prepared = root / "registry.nlindex"
        baseline = root / "baseline"
        baseline.write_text("new-lang-registry 1\n")

        def registry(*args, error=None):
            p = subprocess.run([cli, *args], cwd=root, text=True, capture_output=True, timeout=30)
            assert p.returncode == (1 if error else 0), p
            assert token not in p.stdout + p.stderr
            if error:
                assert error in p.stderr, p
            return p.stdout

        def add(url, revision, error=None):
            return registry("registry-add", *trust, *credentials, prepared,
                            f"git+{url}#{revision}", error=error)

        add(public, wrapper, error="no version of 'tools'")
        assert not prepared.exists()
        registry("registry-add", *trust, *credentials, "--target", "x86_64-unknown-linux-gnu",
                 "--target", "invalid-unknown-none", prepared, f"git+{private}#{commit}", error="E_TARGET")
        assert not prepared.exists()
        report = add(private, commit)
        assert "Native check data (host): 1 roots" in report and ", 0 object bytes" not in report, report
        stamp = prepared.stat().st_mtime_ns
        report = registry("registry-add", *trust, *credentials, "--target", "x86_64-unknown-linux-gnu",
                          "--target", "aarch64-unknown-linux-gnu", "--target", "x86_64-unknown-linux-gnu",
                          prepared, f"git+{private}#{commit}")
        assert "unchanged" in report and report.count("Native check data") == 2, report
        assert "x86_64-unknown-linux-gnu" in report and "aarch64-unknown-linux-gnu" in report
        assert prepared.stat().st_mtime_ns == stamp
        original = prepared.read_bytes()
        add(public, commit, error="changed published release tools@1.0.0")
        add(public, broken_release, error="missing public module")
        add(public, wrong_type, error="E_TYPE")
        add(public, unresolved, error="missing module file")
        add(public, private_only, error="has no public declarations")
        assert prepared.read_bytes() == original
        add(public, newer)
        add(public, wrapper)
        assert prepared.read_text() == baseline.read_text() + entries
        assert "new releases: 3" in registry("check-registry", baseline, prepared)
        registry("check-registry", prepared, baseline, error="removed published release")
        reordered = root / "reordered"
        reordered.write_text("new-lang-registry 1\n# reordered\n" + "\n".join(reversed(entries.splitlines())))
        assert "new releases: 0" in registry("check-registry", prepared, reordered)
        reordered.write_text(prepared.read_text().replace(newer, wrapper))
        registry("check-registry", prepared, reordered, error="changed published release tools@1.1.0")
        # A competing index change during dependency download must be preserved.
        race = root / "race-helper"
        race.write_text(f"""#!{sys.executable}
import os
with open({str(prepared)!r}, "a") as out:
    print("# concurrent writer", file=out)
os.execv({str(helper)!r}, [{str(helper)!r}, "get"])
""")
        race.chmod(0o700)
        registry("registry-add", *trust, "--credential-helper", private, race, prepared,
                 f"git+{public}#{correct}", error="registry changed during verification")
        assert "# concurrent writer" in prepared.read_text() and correct not in prepared.read_text()
        # Clients use two generic instantiations and a second module backed
        # by a private dependency. A failing assertion must never run here.
        good = root / "example client.lang"
        good.write_text('from zextra import keep\nimport service\n'
                        'val n = keep(service.value())\nval word = keep("test")\n'
                        'assert n != 42\nconsole.write_line(word)?\n')
        bad = root / "bad.lang"
        source = f"git+{public}#{correct}"
        before_clients = prepared.read_bytes()
        bad.write_text('console.write_line("unrelated")?\n')
        registry("registry-add", *trust, *credentials, "--client", bad,
                 prepared, source, error="must import a public module")
        bad.write_text('from zextra import keep\nval n: Int = keep("wrong")\n')
        registry("registry-add", *trust, *credentials, "--client", good, "--client", bad,
                 prepared, source, error="E_TYPE")
        registry("registry-add", *trust, *credentials, "--test-client", good,
                 prepared, source, error="no @test")
        tests = root / "checks.lang"
        tests.write_text("import service\n@test\nfunction result_check():\n    assert service.value() == 0\n")
        registry("registry-add", *trust, *credentials, "--test-client", tests,
                 prepared, source, error="E_ASSERT")
        assert prepared.read_bytes() == before_clients
        tests.write_text("import service\n@test\nfunction result_check():\n    assert service.value() == 42\n")
        report = registry("registry-add", *trust, *credentials, "--test-client", tests,
                          "--client", good, "--target", "host",
                          "--target", "x86_64-unknown-linux-gnu", "--target", "aarch64-unknown-linux-gnu",
                          prepared, source)
        assert "PASS" in report and "result_check" in report, report
        assert "Linked client" in report and report.count("Compiled client") == 2, report
        assert "Native check service" in report and "Native check zextra" in report, report
        assert correct in prepared.read_text() and "# concurrent writer" in prepared.read_text()
        assert not (root / "registry.nlindex.lock").exists()
        publish(entries)
        pinned_manifest = manifest.read_bytes()
        client("fetch", *trust, *credentials)
        saved = snapshot.read_bytes()
        assert b"return 99" not in saved and b"return 42" in saved
        client("lock")
        assert "tools@1.1.0" not in lock.read_text() and commit in lock.read_text()
        snapshot.unlink()
        client("fetch", *trust, *credentials)
        assert snapshot.read_bytes() == saved
        # A second workspace has only the manifest and lock, without any cached sources.
        clean = root / "clean"
        clean.mkdir()
        shutil.copy(manifest, clean)
        shutil.copy(lock, clean)
        subprocess.run([cli, "fetch", *trust, *credentials, clean / manifest.name],
                       cwd=root, check=True, capture_output=True, timeout=30)
        assert (clean / snapshot.name).read_bytes() == saved
        publish(entries + entries)
        client("fetch", "--update", *trust, error="duplicate registry entry")
        publish(entries + f"unused 1.0.0 git+{public}#main\n")
        client("fetch", "--update", *trust, error="full lowercase commit ID")
        publish(entries.replace(newer, wrapper))
        client("fetch", "--update", *trust, error="changed published release tools@1.1.0")
        publish(entries.replace(f"tools 1.1.0 git+{public}#{newer}\n", ""))
        client("fetch", "--update", *trust, error="removed published release tools@1.1.0")
        publish(entries + f"tools 1.2.0 git+{public}#{wrapper}\n")
        client("fetch", "--update", *trust, error="registry release does not match")
        publish(entries.replace(public, "file:///tmp/ignored"))
        client("fetch", "--update", *trust, error="invalid or duplicate registry entry")
        assert snapshot.read_bytes() == saved
        publish(entries + f"wrapper 3.0.0 git+{public}#{wrapper3}\n")
        client("fetch", "--update", *trust)
        assert snapshot.read_bytes() != saved
        # A normal locked fetch can restore the old release graph for rollback.
        manifest.write_bytes(pinned_manifest)
        client("fetch", *trust)
        assert snapshot.read_bytes() == saved
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    run("lock")
    run("fetch")
    run("lock", "--check")
    for path in (store, root / "package.nlpkg.lock"):
        assert token.encode() not in path.read_bytes() and bytes(helper) not in path.read_bytes()
    client("lock", "--check")
    client("fetch")
    assert subprocess.check_output([cli, "start", "--package", manifest, "--locked", main],
                                   text=True, timeout=20) == "42\n"
    shutil.copy(main, clean)
    assert subprocess.check_output([cli, "start-jit", "--package", clean / manifest.name,
                                    "--locked", clean / main.name], text=True, timeout=30) == "42\n"
