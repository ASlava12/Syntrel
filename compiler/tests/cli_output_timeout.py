"""A stalled consumer must not strand the process or lose the prefix count."""
import fcntl
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile

cli = sys.argv[1]
policy = ["--output-timeout-ms", "150"]
payload = bytes(range(256)) * 8192


def failure(count):
    return f"error[E_ENTRY_ERR]: entry returned Err(ConsoleError.WriteFailed(written = {count}))\n".encode()


def stalled(cmd, source, merged=False, use_socket=False):
    source.seek(0)
    if use_socket:
        reader, writer = socket.socketpair()
        writer.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 16384)
    else:
        r, w = os.pipe()
        reader, writer = os.fdopen(r, "rb"), os.fdopen(w, "wb")
    with reader, writer:
        flags = fcntl.fcntl(writer, fcntl.F_GETFL)
        result = subprocess.run(cmd, stdin=source, stdout=writer,
                                stderr=writer if merged else subprocess.PIPE, timeout=8)
        assert not (fcntl.fcntl(writer, fcntl.F_GETFL) ^ flags) & os.O_NONBLOCK
        writer.close()
        if use_socket:
            reader.settimeout(3)
            with reader.makefile("rb") as stream:
                prefix = stream.read()
        else:
            prefix = reader.read()
        if result.returncode != 1 or not 0 < len(prefix) < len(payload) or not payload.startswith(prefix):
            raise AssertionError((cmd, result, len(prefix)))
        if not merged and result.stderr != failure(len(prefix)):
            raise AssertionError((cmd, result, len(prefix)))


with tempfile.TemporaryDirectory() as work, tempfile.TemporaryFile() as source:
    binary = Path(work) / "copy"
    program = Path(work) / "copy.lsyn"
    program.write_text("""@entry
function main() -> Result[ExitStatus, ConsoleError]:
    for part in stdin.chunks(2097152):
        match part:
            case Ok(data):
                stdout.write_bytes(data)?
            case Err(_):
                return Ok(ExitStatus(2))
    return Ok(ExitStatus(0))
""")
    source.write(payload)
    source.flush()
    subprocess.run([cli, "build", *policy, program, binary], check=True, timeout=30)
    commands = [[cli, mode, *policy, program] for mode in ("start", "start-jit")] + [[binary]]
    if sys.platform in ("darwin", "linux"):
        for extra in ([], ["--wall-ms", "5000"]):
            bundle = Path(work) / f"output-{len(extra)}"
            subprocess.run([cli, "build-bundle", *policy, *extra, bundle, f"copy={program}"],
                           check=True, timeout=30)
            commands.append([bundle / "run", "copy"])
    for cmd in commands:
        stalled(cmd, source)
        stalled(cmd, source, merged=True)
        stalled(cmd, source, use_socket=True)
        source.seek(0)
        result = subprocess.run(cmd, stdin=source, capture_output=True, timeout=10)
        assert (result.returncode, result.stdout, result.stderr) == (0, payload, b"")
        r, w = os.pipe()
        os.close(r)
        with os.fdopen(w, "wb") as writer:
            result = subprocess.run(cmd, input=b"x", stdout=writer, stderr=subprocess.PIPE, timeout=8)
            assert result.returncode == 1 and result.stderr == failure(0), result
    # Fill stderr before launch. Recover in language code and report the
    # exact prefix over the other stream, without a launcher diagnostic.
    program.write_text("""@entry
function main() -> Result[ExitStatus, ConsoleError]:
    match stderr.write_line("blocked"):
        case Err(ConsoleError.WriteFailed(n)):
            stdout.write_line(f"accepted {n}")?
            return Ok(ExitStatus(42))
        case Ok(_) | Err(_):
            return Ok(ExitStatus(1))
""")
    subprocess.run([cli, "build", *policy, program, binary], check=True, timeout=30)
    for cmd in [[cli, mode, *policy, program] for mode in ("start", "start-jit")] + [[binary]]:
        r, w = os.pipe()
        with os.fdopen(r, "rb") as reader, os.fdopen(w, "wb") as writer:
            os.set_blocking(w, False)
            try:
                while True:
                    os.write(w, b"z" * 512)
            except BlockingIOError:
                pass
            os.set_blocking(w, True)
            result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=writer, timeout=8)
            assert result.returncode == 42 and result.stdout == b"accepted 0\n", result
    for opts in [["start", policy[0], "0"], ["start", policy[0], "4294967296"],
                 ["start-jit", *policy, *policy], ["run", *policy]]:
        result = subprocess.run([cli, *opts, program], capture_output=True, timeout=8)
        assert result.returncode and b"E_ARGUMENT" in result.stderr, result

    # The script propagates both the input error and ConsoleError. Verify
    # actual byte counts after process projection in all three modes.
    copy = Path(__file__).resolve().parents[2] / "examples/working/copy_stdin.lsyn"
    subprocess.run([cli, "build", *policy, copy, binary], check=True, timeout=30)
    for cmd in [[cli, mode, *policy, copy] for mode in ("start", "start-jit")] + [[binary]]:
        source.seek(0)
        result = subprocess.run(cmd, stdin=source, capture_output=True, timeout=15)
        assert (result.returncode, result.stdout, result.stderr) == (0, payload, b""), result.returncode
    # One write makes the prefix length independent of pipe capacity.
    program.write_text("for part in stdin.chunks(2097152):\n    stdout.write_bytes(part?)?\n")
    subprocess.run([cli, "build", *policy, program, binary], check=True, timeout=30)
    for cmd in [[cli, mode, *policy, program] for mode in ("start", "start-jit")] + [[binary]]:
        stalled(cmd, source)
