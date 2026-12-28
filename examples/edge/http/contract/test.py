"""Check the tracked parser and run an alternate contract in the real worker."""
import copy
import json
import os
from pathlib import Path
import select
import shutil
import socket
import subprocess
import sys
import tempfile

folder = Path(__file__).resolve().parent
src = folder.parents[1] / "src"
cli = Path(sys.argv[1]).resolve()
# Historic input format is exercised only through the explicit legacy adapter.
spec = {
  "protocol": "HTTP/1.1",
  "target": "origin_or_absolute",
  "body": "forbidden",
  "max_header_bytes": 16384,
  "unknown_headers": "validate",
  "headers": [
    {"name": "Host", "rule": "authority_once"},
    {"name": "Connection", "rule": "close_tokens"},
    {"name": "Transfer-Encoding", "rule": "reject"},
    {"name": "Content-Length", "rule": "reject"}
  ]
}


def exercise(worker, sites):
    with subprocess.Popen([worker, "--http-local", sites], stdout=subprocess.PIPE) as proc:
        try:
            assert select.select([proc.stdout], [], [], 5)[0], "worker startup timeout"
            address = proc.stdout.readline().decode().strip()
            port = int(address.split(":")[1])

            def check(data, code=400, count=1, split=None):
                with socket.create_connection(("127.0.0.1", port), timeout=4) as sock:
                    if split:
                        sock.sendall(data[:split])
                        assert not select.select([sock], [], [], 0.05)[0]
                        data = data[split:]
                    sock.sendall(data)
                    with sock.makefile("rb") as stream:
                        response = stream.read()
                    assert response.count(b"HTTP/1.1 ") == count, response
                    assert response.count(f"HTTP/1.1 {code} ".encode()) == count, response
                    if code == 200:
                        assert response.endswith(b"ok"), response

            base = b"GET / HTTP/1.1\r\nHost: alpha.test\r\n"
            close = b"Connection: close\r\n"
            valid = base + close + b"X-Id: a\r\n"
            check(base + close + b"\r\n")
            check(valid + b"\r\n", 200)
            check(valid.replace(b"GET / ", b"GET http://alpha.test/ ") + b"\r\n")
            check(valid + b"X-Pass: a\r\nX-Pass: b\r\nX-Once: 1\r\n\r\n", 200)
            for extra in [b"x-iD: b", b"X-Once: a\r\nx-once: b", b"X-Other: v",
                          b"X-Block: v", b"Content-Length: 0", b"Transfer-Encoding: chunked"]:
                check(valid + extra + b"\r\n\r\n")
            check(base + b"x-id: x\r\n\r\n" + valid + b"\r\n", 200, 2)
            prefix = valid + b"X-Pass: "
            limit = prefix + b"a" * (128 - len(prefix) - 4) + b"\r\n\r\n"
            check(limit, 200, split=127)
            check(limit[:-4] + b"b\r\n\r\n")
        finally:
            proc.terminate()


with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    generator = tmp / "generate"
    subprocess.run([cli, "build", "-O2", folder / "generate.lsyn", generator], check=True)
    expected = (src / "http1_request.lsyn").read_bytes()
    contract = tmp / "legacy.json"
    contract.write_text(json.dumps(spec))
    for command in [[generator], [cli, "start", folder / "generate.lsyn"],
                    [cli, "start-jit", folder / "generate.lsyn"]]:
        assert subprocess.check_output(command) == expected, "regenerate http1_request.lsyn"
        assert subprocess.check_output(command + [contract]) == expected, "regenerate http1_request.lsyn"

    path = tmp / "profile.json"

    def reject(source):
        path.write_text(source)
        result = subprocess.run([generator, path], capture_output=True)
        assert result.returncode == 2 and result.stderr and not result.stdout, source

    reject('{"body":"forbidden",' + json.dumps(spec)[1:])
    rules = spec["headers"]
    for change in [dict(extra=True), dict(body="allow"), dict(target="any"),
                   dict(protocol="HTTP/2"), dict(unknown_headers="allow"),
                   dict(max_header_bytes=16385), dict(max_header_bytes=0),
                   dict(headers=rules[:-1]), dict(headers=rules[1:])]:
        reject(json.dumps({**spec, **change}))
    for name in ["Host", "Connection", "Content-Length", "Transfer-Encoding"]:
        modified = copy.deepcopy(spec)
        next(h for h in modified["headers"] if h["name"] == name)["rule"] = "allow"
        reject(json.dumps(modified))
    for field in [dict(name="hOST", rule="authority_once"), dict(name='a"\nb', rule="allow"),
                  dict(name="X", rule="bad"), dict(name="X", rule="allow", extra=1), dict(name="X")]:
        reject(json.dumps({**spec, "headers": rules + [field]}))

    custom = dict(spec, target="origin", max_header_bytes=128, unknown_headers="reject")
    core = {"host", "connection", "transfer-encoding", "content-length"}
    custom["headers"] = [h for h in rules if h["name"].lower() in core]
    custom["headers"].extend([
        dict(name="X-Id", rule="required_once"), dict(name="X-Once", rule="unique"),
        dict(name="X-Pass", rule="allow"), dict(name="X-Block", rule="reject"),
    ])
    path.write_text(json.dumps(custom))
    # Build profiles from Syntrel source, without a JSON input or generated parser.
    native = tmp / "http/contract"
    native.mkdir(parents=True)
    shutil.copytree(src, tmp / "src")
    # Repeated values must not copy the growing prefix on every occurrence.
    probe = tmp / "src/quoted_parser.lsyn"
    shutil.copyfile(folder.parent / "quoted_parser.lsyn", probe)
    limit = ["--list-work-bytes", "131072"]
    binary = tmp / "quoted"
    subprocess.run([cli, "build", "-O2", *limit, probe, binary], check=True)
    for command in [[cli, "start", *limit, probe], [cli, "start-jit", *limit, probe], [binary]]:
        for layout in ("single", "repeat"):
            subprocess.run([*command, "512", "1", layout, "short"], check=True, timeout=30)
    parser = tmp / "src/http1_request.lsyn"
    script = native / "regenerate.sh"
    shutil.copyfile(folder / script.name, script)
    env = dict(os.environ, SYNTREL=str(cli))
    for module in folder.glob("*.lsyn"):
        shutil.copyfile(module, native / module.name)
    definition = native / "request.lsyn"
    driver = native / "generate.lsyn"
    imports = 'module request\nfrom profile import http1, Target, Unknown, Header, Rule\n\n'

    def define(args):
        definition.write_text(imports + "public const REQUEST = http1(" + args + ")\n")

    define("")
    assert subprocess.check_output([cli, "start", driver]) == expected
    define('headers = [Header("IF-none-match", Rule.Allow)]')
    explicit = subprocess.check_output([cli, "start", driver])
    assert b"field_if_none_match" not in explicit and b"field_if_match" in explicit
    define('headers = [Header("IF-match", Rule.Reject)]')
    explicit = subprocess.check_output([cli, "start", driver])
    assert b"field_if_match" not in explicit and b"field_if_none_match" in explicit
    assert b"field_if_range" in explicit
    define('headers = [Header("Range", Rule.Allow)]')
    explicit = subprocess.check_output([cli, "start", driver])
    assert b"fields.collect_quoted(" in explicit and b"field_if_range" not in explicit
    for args in ['target = "origin"', 'headers = [Header("X", Rule.Missing)]',
                 'headers = [Header("X", "allow")]', 'max_header_bytes = -1']:
        define(args)
        result = subprocess.run([cli, "check", driver], capture_output=True)
        assert result.returncode and b"request.lsyn" in result.stderr, (args, result.stderr)
    for args in ['max_header_bytes = 4', 'max_header_bytes = 16385',
                 'headers = [Header("hOsT", Rule.Allow)]',
                 'headers = [Header("Content-Length", Rule.Allow)]',
                 'headers = [Header("X", Rule.AuthorityOnce)]',
                 'headers = [Header("X", Rule.CloseTokens)]',
                 'headers = [Header("A B", Rule.Unique)]',
                 'headers = [Header("X", Rule.Unique), Header("x", Rule.Allow)]']:
        define(args)
        result = subprocess.run([cli, "start", driver], capture_output=True)
        assert result.returncode == 2 and result.stderr and not result.stdout, (args, result)
    failed = subprocess.run(["sh", script], env=env, capture_output=True)
    assert failed.returncode and parser.read_bytes() == expected
    assert list(parser.parent.glob("http1_request.*")) == [parser]
    define('''target = Target.Origin, max_header_bytes = 128,
    unknown_headers = Unknown.Reject,
    headers = [
        Header("X-Id", Rule.RequiredOnce),
        Header("X-Once", Rule.Unique),
        Header("X-Pass", Rule.Allow),
        Header("X-Block", Rule.Reject)]''')
    generated = subprocess.check_output([cli, "start", driver])
    assert generated == subprocess.check_output([generator, path])
    subprocess.run(["sh", script], env=env, check=True)
    assert parser.read_bytes() == generated
    worker = tmp / "edge"
    subprocess.run([cli, "build", "-O2", tmp / "src/worker.lsyn", worker], check=True)
    sites = tmp / "sites.json"
    sites.write_text('[{"host":"alpha.test","owner":"operator","routes":[{"path":"/","body":"ok"}]}]')
    exercise(worker, sites)
