"""Interrupt an active JSONL reader and exercise both ends of its pipes."""
import array
import csv
import fcntl
import os
from pathlib import Path
import runpy
import signal
import subprocess
import sys
import tempfile
import termios
import time

sys.dont_write_bytecode = True
from log_corpus import record


def end_early(command, payload, interrupt, expected):
    # Keep the writer open throughout. In particular SIGINT must not be
    # confused with a successful EOF, even in the middle of a UTF-8 scalar.
    r, w = os.pipe()
    with os.fdopen(r, "rb", buffering=0) as reader, os.fdopen(w, "wb", buffering=0) as writer:
        if writer.write(payload) != len(payload):
            raise AssertionError("short pipe preload")
        with subprocess.Popen(command, stdin=reader, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, start_new_session=True) as proc:
            try:
                if interrupt:
                    # Observe the child consuming the preloaded bytes, not a
                    # fixed delay which may interrupt compilation or linking.
                    remaining = array.array("i", [0])
                    deadline = time.monotonic() + 15
                    while True:
                        fcntl.ioctl(reader, termios.FIONREAD, remaining, True)
                        if not remaining[0]:
                            break
                        if proc.poll() is not None or time.monotonic() > deadline:
                            raise AssertionError((command, "input not consumed", remaining[0]))
                        time.sleep(.002)
                reader.close()
                if interrupt:
                    proc.send_signal(signal.SIGINT)
                out, err = proc.communicate(timeout=10)
                actual = proc.returncode, out, err
                if actual != expected:
                    raise AssertionError((command, actual, expected))
                # Both output streams reached EOF. No inherited input descriptor
                # should keep the upstream producer alive either.
                os.set_blocking(writer.fileno(), False)
                try:
                    writer.write(b"x")
                except BrokenPipeError:
                    pass
                else:
                    raise AssertionError((command, "stdin reader still open"))
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()


def closed_output(command, row):
    r, w = os.pipe()
    os.close(r)
    with os.fdopen(w, "wb") as writer:
        result = subprocess.run(command, input=row, stdout=writer, stderr=subprocess.PIPE, timeout=15)
    failure = b"error[E_ENTRY_ERR]: entry returned Err(ConsoleError.WriteFailed(written = 0))\n"
    if result.returncode != 1 or result.stderr != failure:
        raise AssertionError((command, result.returncode, result.stderr))


cli, source = sys.argv[1:]
with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "summary"
    subprocess.run([cli, "build", source, app], check=True, timeout=40)
    for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
        row = record("ok") + b"\n"
        end_early(command, row + b'{"message":"\xf0\x9f', True, (-signal.SIGINT, b"", b""))
        end_early(command, row + b"{}\n", False, (2, b"", b"line 2: invalid record\n"))
        closed_output(command, row)


# A misbehaving program may write more than both pipe capacities before
# consuming stdin. Check the benchmark itself can report such failures.
benchmark = Path(__file__).resolve().parents[1] / "benchmark-log.py"
tools = runpy.run_path(str(benchmark))
measure = tools["measure"]
block = b"x" * (1024 * 1024)
for body in ("sys.stdout.buffer.write(data); sys.stderr.buffer.write(data); sys.stdin.buffer.read()",
             "sys.stdin.close(); sys.stdout.buffer.write(b'ok')"):
    child = [sys.executable, "-c", "import sys; data = b'x'*1048576; " + body]
    try:
        measure(child, block, 2, b"ok", None)
    except RuntimeError as failure:
        _, status, out, err, reason = failure.args[0]
        if status or not ((out and err and len(out) <= 4096 and len(err) <= 4096) or
                          (reason == "early close" and out == b"ok" and not err)):
            raise
    else:
        raise AssertionError("benchmark accepted an incomplete or noisy run")

# Machine-readable samples keep acquisition order when the modes rotate.
result = subprocess.run([sys.executable, benchmark, "--cli", cli, "--file", "--samples",
                         "--runs", "2", "--record-bytes", "4096", "--modes", "python", "aot"],
                        capture_output=True, text=True, timeout=30, check=True)
rows = list(csv.DictReader(result.stdout.splitlines()))
assert [(r["mode"], r["run"]) for r in rows] == [
    ("python", "1"), ("aot", "1"), ("aot", "2"), ("python", "2")], rows
for sample in rows:
    assert sample["input"] == "file" and sample["MiB"] == "1"
    assert float(sample["ms"]) > 0 and float(sample["peak_RSS_MiB"]) > 0
    assert (int(sample["binary_bytes"] or 0) > 0) == (sample["mode"] == "aot")

if sys.platform.startswith("linux"):
    # A fork from the Python generator can otherwise set the RSS floor
    # even for an executable which does no work of its own.
    with tempfile.TemporaryDirectory() as work:
        meter = tools["build_meter"](work)
        reserve = bytearray(32 * 1024**2)
        _, peak, _ = measure(["/bin/true"], b"", 0, b"", None, meter)
        assert peak < len(reserve) / 1024**2, peak
        try:
            measure(["/bin/false"], b"", 0, b"", None, meter)
        except RuntimeError as error:
            assert error.args[0][1] == 1, error
        else:
            raise AssertionError("Linux meter lost the child's exit code")
