"""Check the Syntrel generator against an independent loopback responder."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time

cli = sys.argv[1]
src = Path(__file__).with_name("client.lsyn")
base = b"GET / HTTP/1.1\r\nHost: alpha.test\r\n"
headers = (b"User-Agent: Syntrel-Bench/1.0\r\nAccept: text/plain, */*;q=0.8\r\n"
           b"Accept-Language: en-US,en;q=0.9\r\nCache-Control: no-cache\r\nConnection: keep-alive\r\n")
body = b"\x00\xffresult"
head = b"HTTP/1.1 200 OK\r\ncOntEnt-Length: 8\r\n\r\n"


def serve(sock, request, depth, broken, payload, delayed, index, warm, kinds, startup=False, requested=None):
    with sock:
        sock.settimeout(10)
        frames = 0
        prefix = bytearray()
        if kinds is not None:
            while len(prefix) <= len(base):
                part = sock.recv(len(base) + 1 - len(prefix))
                assert part
                prefix.extend(part)
            kinds[index] = prefix[-1:] == b"X"
            if not kinds[index]:
                request = base + headers + b"\r\n"
        batch = request * depth
        response = head.replace(b": 8", f": {len(payload)}".encode())
        if requested is not None:
            first, last = requested
            total = len(payload)
            payload = payload[first:last + 1]
            response = (f"HTTP/1.1 206 Partial Content\r\nContent-Length: {len(payload)}\r\n"
                        f"cONTENT-rANGE:\tByTeS {first}-{last}/{total} \t\r\n\r\n").encode()
        while True:
            data = prefix if not frames else bytearray()
            while len(data) < len(batch):
                chunk = sock.recv(len(batch) - len(data))
                if not chunk:
                    assert not data
                    return frames
                data.extend(chunk)
            assert data == batch
            if broken and frames >= 100:
                sock.sendall(broken)
                return frames
            if warm is not None:
                # The first accepted peer delays its final warm-up response.
                # Other workers must not start measuring during this pause.
                if index == 0 and frames == 99:
                    time.sleep(0.08)
                    warm.set()
                if frames == 100:
                    assert warm.is_set(), "measured request before all workers warmed up"
            if delayed and frames == 100 and (kinds is None or kinds[index]):
                time.sleep(0.06)
            prefix = response
            reply = (prefix + payload) * depth
            if startup and frames == 0 and index == 0:
                # The metric must include the final byte of the whole first
                # batch even if all other peers already completed theirs.
                sock.sendall(reply[:-1])
                time.sleep(0.06)
                sock.sendall(reply[-1:])
            elif frames == 0:
                sock.sendall(reply[:12])
                sock.sendall(reply[12:len(prefix) + 2])
                sock.sendall(reply[len(prefix) + 2:])
            else:
                sock.sendall(reply)
            frames += depth


def check(command, count=1, depth=1, stats=False, profile=(), broken=None, payload=body, delayed=False, threads=1, cpu=False, startup=False):
    path.write_bytes(payload)
    extra = headers if profile == ("headers",) else b""
    requested = None
    if profile and profile[0] == "range":
        requested = tuple(map(int, profile[1:]))
        extra = f"Range: bytes={requested[0]}-{requested[1]}\r\n".encode()
    kinds = [None] * count if profile and profile[0] == "mixed" else None
    if profile and profile[0] in ("field", "mixed"):
        extra = b"X-Data: " + b"x" * int(profile[-1]) + b"\r\nConnection: keep-alive\r\n"
    with socket.socket() as listener, ThreadPoolExecutor(max_workers=count) as pool:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(10)
        args = [str(listener.getsockname()[1]), str(count), path, "0.025s"]
        if threads > 1:
            args.extend(["threads", str(threads)])
        if stats:
            args.append("peer-stats")
        if cpu:
            args.append("client-cpu")
        if startup:
            args.append("startup")
        if depth != 1:
            args.extend(["pipeline", str(depth)])
        with subprocess.Popen([*command, *args, *profile], stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
            warm = threading.Event() if threads > 1 and depth == 1 else None
            jobs = [pool.submit(serve, listener.accept()[0], base + extra + b"\r\n", depth,
                                broken, payload, delayed, i, warm, kinds, startup, requested) for i in range(count)]
            try:
                out, err = p.communicate(timeout=20)
            finally:
                if p.poll() is None:
                    p.kill()
            totals = [job.result() for job in jobs]
            if broken:
                assert p.returncode == 1 and not out and b"Invalid HTTP" in err, (out, err)
                return
            assert p.returncode == 0 and not err, (command, out, err)
            fields = out.strip().split(b",")
            if startup:
                connected, served = map(int, fields[-2:])
                assert 0 < connected <= served and served >= 50000000, fields
                fields = fields[:-2]
            if cpu:
                elapsed, busy, peak, run, summary = map(int, fields[-5:])
                fields = fields[:-5]
                assert elapsed >= 25000000 and 0 < peak <= busy <= peak * threads
                assert run > 0 and summary >= 0
                assert int(fields[1]) == (int(fields[0]) * 10**9 + elapsed // 2) // elapsed
                if delayed:
                    assert elapsed >= 50000000 and peak < elapsed, (elapsed, peak)
            assert len(fields) == (9 if stats else 4) + (4 if kinds else 0)
            measured = [n - ((100 + depth - 1) // depth) * depth for n in totals]
            assert min(measured) > 0 and int(fields[0]) == sum(measured)
            assert int(fields[1]) > 0 and 0 <= float(fields[2]) <= float(fields[3])
            if kinds:
                assert sum(kinds) == int(profile[1])
                for kind, offset in ((False, -4), (True, -2)):
                    assert sum(n for n, flag in zip(measured, kinds) if flag == kind) == int(fields[offset])
                    assert float(fields[offset + 1]) >= 0
            if delayed and kinds:
                assert int(fields[-2]) == 1 and float(fields[-1]) >= 50, fields
            elif delayed:
                assert measured == [1] and float(fields[3]) >= 50, fields
            if stats:
                assert [int(x) for x in fields[4:6]] == [min(measured), max(measured)]
                assert float(fields[6]) <= float(fields[7]) <= float(fields[8])


def check_stalled(command, corrupt=False):
    # The last byte is beyond the first read. A corrupted tail must fail
    # after the measured peer has already completed its requests.
    path.write_bytes(body)
    slow = path.with_name("slow")
    payload = bytes(range(256)) * 1024
    slow.write_bytes(payload)
    with socket.socket() as listener, ThreadPoolExecutor(max_workers=1) as pool:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(10)
        args = [str(listener.getsockname()[1]), "1", path, "25ms", "stalled", "1", slow]
        with subprocess.Popen([*command, *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
            try:
                fast = pool.submit(serve, listener.accept()[0], base + headers + b"\r\n",
                                   1, None, body, False, 0, None, None)
                with listener.accept()[0] as blocked:
                    blocked.settimeout(10)
                    request = base.replace(b"GET / ", b"GET /slow ") + b"\r\n"
                    with blocked.makefile("rb") as stream:
                        assert stream.read(len(request)) == request
                    prefix = head.replace(b": 8", f": {len(payload)}".encode())
                    blocked.sendall(prefix + payload[:-1] + (b"!" if corrupt else payload[-1:]))
                    out, err = p.communicate(timeout=20)
                measured = fast.result() - 100
                assert measured > 0
                if corrupt:
                    assert p.returncode == 1 and not out and b"Invalid HTTP" in err, (out, err)
                else:
                    assert p.returncode == 0 and not err and int(out.split(b",")[0]) == measured, (out, err)
            finally:
                if p.poll() is None:
                    p.kill()


with tempfile.TemporaryDirectory() as work:
    path = Path(work) / "expected"
    client = Path(work) / "client"
    subprocess.run([cli, "build", "-O2", src, client], check=True, timeout=30)
    for cmd in ([cli, "start", src], [cli, "start-jit", src], [client]):
        check_stalled(cmd)
        check(cmd, startup=True)
        check(cmd, 3, 2, profile=("range", "1", "5"), threads=2)
        check(cmd, 3, threads=2, startup=True)
        check(cmd, 7, 3, True, ("mixed", "3", "512"), threads=4, cpu=True, startup=True)
        check(cmd, delayed=True, cpu=True)
        check(cmd, 5, threads=2, cpu=True)
        check(cmd, 7, 3, True, ("mixed", "3", "512"), threads=4, cpu=True)
        check(cmd, 2, 3, True, ("headers",))
        check(cmd, 5, 3, True, ("headers",), threads=2)
        check(cmd, 5, 3, True, ("headers",), threads=4)
        check(cmd, 7, 3, True, ("mixed", "3", "512"), threads=4)
    check_stalled([client], corrupt=True)
    check([client], 5, 1, False, ("mixed", "4", "0"))
    check([client])
    check([client], delayed=True)
    check([client], 2, profile=("mixed", "1", "4096"), delayed=True)
    check([client], 4, threads=4, stats=True)
    check([client], depth=2, payload=bytes(range(256)) * 256)
    check([client], payload=b"")
    check([client], 4, 8, True, ("field", "16314"))
    for bad in (head + b"x" * 8, head.replace(b"200", b"404") + body,
                head.replace(b": 8", b": 7") + body, head + body[:3],
                head.replace(b": 8", b": 18446744073709551624") + body,
                head.replace(b": 8", b": 8, 8") + body,
                head.replace(b": 8", b": +8") + body,
                head.replace(b"200", b"0200") + body,
                head.replace(b"200", b"20x") + body,
                head[:-2] + b"Content-Length: 8\r\n\r\n" + body,
                head[:-2] + b"Transfer-Encoding: chunked\r\n\r\n" + body):
        check([client], broken=bad)
    check([client], profile=("range", "7", "7"))
    check([client], profile=("range", "0", "7"))
    partial = b"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 1-3/8\r\nContent-Length: 3\r\n\r\n"
    for bad in (partial.replace(b"206", b"200"), partial.replace(b"bytes", b"items"),
                partial.replace(b"Content-Range", b"Other"),
                partial[:-2] + b"Transfer-Encoding: chunked\r\n\r\n",
                partial.replace(b"1-3/8", b"2-4/8"), partial.replace(b"1-3/8", b"1-3/9"),
                partial.replace(b"1-3/8", b"1/3-8"), partial.replace(b": 3", b": 8"),
                partial[:-2] + b"Content-Range: bytes 1-3/8\r\n\r\n"):
        check([client], profile=("range", "1", "3"), broken=bad + body[1:4])
    check([client], profile=("range", "1", "3"), broken=partial + b"BAD")
    for opts in (["1s", "range", "5", "2"], ["1s", "range", "0", "8"], ["1s", "threads", "2"], ["1s", "threads", "0"], ["0s"], ["1ms", "field", "16315"], ["1s", "pipeline", "0"]):
        p = subprocess.run([client, "1", "1", path, *opts], capture_output=True, timeout=5)
        assert p.returncode == 1 and b"Usage:" in p.stderr and not p.stdout

# Compare clients or servers one at a time. Reject ambiguous combinations
# before attempting to execute any of these placeholder paths.
for opts in ([], ["--workers", "2", "--launcher", "group", "--baseline", "other"],
             ["--workers", "2", "--launcher", "group", "--baseline-launcher", "other"]):
    result = subprocess.run([sys.executable, "-B", src.with_name("run.py"), "edge", "client",
                             "--baseline-client", "old", *opts], capture_output=True, timeout=5)
    assert result.returncode == 2 and b"--baseline-client" in result.stderr, result

# Reject unsupported modes before trying to start either program.
cmd = [sys.executable, "-B", src.with_name("run.py"), "edge", "client", "--split-cpus"]
result = subprocess.run(cmd, capture_output=True, timeout=5)
assert result.returncode == 2 and b"error: --split-cpus" in result.stderr, result
if sys.platform == "linux":
    import os
    import shutil
    if shutil.which("taskset"):
        cpu = str(min(os.sched_getaffinity(0)))
        result = subprocess.run(["taskset", "-c", cpu, *cmd, "--workers", "1"],
                                capture_output=True, timeout=5)
        assert result.returncode == 2 and b"one CPU left" in result.stderr, result
