"""Measure AOT process RSS with equal pending payloads and shared or distinct Bytes."""
from contextlib import ExitStack
import os
from pathlib import Path
import select
import socket
import statistics
import subprocess
import sys
import tempfile

COUNT = 64
SIZE = 1 << 20
PROGRAM = """from std import net

@entry
function main(args: List[Text]) -> Result[Unit]:
    val server = net.serve_local()?
    defer:
        net.Server.close(take server)
    val port = server.port()?
    stdout.write_line(f"{port}")?
    var peers: List[net.Peer] = []
    while peers.length() < COUNT:
        match server.wait()?:
            case net.Event.Data(peer, _):
                peers.append(peer)
            case _:
                assert false
    if args[1] == "shared":
        val data = files.read_bytes(args[0])?
        for peer in peers:
            server.send(peer, data)?
    else:
        for peer in peers:
            val data = files.read_bytes(args[0])?
            server.send(peer, data)?
    # No wait after enqueue. All buffers remain live until Server.close.
    val queued = server.queued_bytes()?
    stdout.write_line(f"{queued}")?
    # Keep the buffers alive while the harness samples the process.
    for part in stdin.chunks():
        ignore part
        break
    return Ok(())
"""


def measure(app, payload, mode):
    with subprocess.Popen([app, payload, mode], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, bufsize=0) as child, ExitStack() as stack:
        try:
            if not select.select([child.stdout], [], [], 10)[0]:
                raise TimeoutError("no listener")
            address = ("127.0.0.1", int(child.stdout.readline()))
            for _ in range(COUNT):
                client = stack.enter_context(socket.create_connection(address, timeout=5))
                client.sendall(b"x")
            if not select.select([child.stdout], [], [], 30)[0]:
                raise TimeoutError("no queue size")
            output = child.stdout.readline()
            if not output:
                raise RuntimeError("no server output")
            if sys.platform == "linux":
                # wait4 can include the parent's pre-exec Python image on Linux.
                lines = Path(f"/proc/{child.pid}/status").read_text().splitlines()
                peak_kib = int(next(line for line in lines if line.startswith("VmHWM:")).split()[1])
            child.stdin.close()
            _, status, usage = os.wait4(child.pid, 0)
            child.returncode = os.waitstatus_to_exitcode(status)
            if child.returncode or output != f"{COUNT * SIZE}\n".encode() or child.stdout.read():
                raise RuntimeError((mode, output, child.stderr.read()))
            return usage.ru_maxrss / 1024**2 if sys.platform == "darwin" else peak_kib / 1024
        finally:
            if child.poll() is None:
                child.kill()


if sys.platform not in ("darwin", "linux"):
    raise SystemExit("unsupported ru_maxrss units on this platform")
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    src, app, payload = root / "queue.lsyn", root / "queue", root / "payload"
    src.write_text(PROGRAM.replace("COUNT", str(COUNT)))
    payload.write_bytes(bytes(range(256)) * (SIZE // 256))
    subprocess.run([Path(sys.argv[1]).resolve(), "build", src, app], check=True, timeout=90)
    samples = {"shared": [], "distinct": []}
    for i in range(5):
        for mode in (reversed(samples) if i % 2 else samples):
            samples[mode].append(measure(app, payload, mode))
    for mode, values in samples.items():
        print(mode, "queued bytes", COUNT * SIZE, "RSS MiB", *[round(v, 3) for v in values],
              "median", round(statistics.median(values), 3))
