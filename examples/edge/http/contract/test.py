"""Check the tracked parser and run an alternate contract in the real worker."""
import copy
import json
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
contract = folder / "request.json"
spec = json.loads(contract.read_bytes())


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
    for command in [[generator], [cli, "start", folder / "generate.lsyn"]]:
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
    shutil.copytree(src, tmp / "src")
    (tmp / "src/http1_request.lsyn").write_bytes(subprocess.check_output([generator, path]))
    worker = tmp / "edge"
    subprocess.run([cli, "build", "-O2", tmp / "src/worker.lsyn", worker], check=True)
    sites = tmp / "sites.json"
    sites.write_text('[{"host":"alpha.test","owner":"operator","routes":[{"path":"/","body":"ok"}]}]')
    exercise(worker, sites)
