"""Run a cross-built Syntrel program with native, deterministic children."""
import errno
import fcntl
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def child(mode):
    if mode == "echo":
        assert sys.argv[3:] == ["two words", "", "$literal"]
        try:
            os.fstat(int(sys.argv[2]))
        except OSError as error:
            assert error.errno == errno.EBADF
        else:
            raise AssertionError("inherited parent descriptor")
        sys.stdout.buffer.write(sys.stdin.buffer.read())
        sys.stderr.buffer.write(b"diagnostic")
        return 127
    if mode == "produce":
        sys.stdout.buffer.write(bytes(range(256)) * 1024)
        return 7
    if mode == "consume":
        assert sys.stdin.buffer.read() == bytes(range(256)) * 1024
        sys.stderr.buffer.write(b"log")
        sys.stdout.buffer.write(b"complete")
    elif mode == "overflow":
        sys.stdout.buffer.write(b"x" * 8193)
    elif mode == "wait":
        time.sleep(30)
    else:
        raise ValueError(mode)
    return 0


if __name__ == "__main__":
    if sys.argv[1] != "run":
        sys.exit(child(sys.argv[1]))
    with tempfile.TemporaryFile() as inherited:
        # Keep the probe away from the low descriptors used by pipes.
        fd = fcntl.fcntl(inherited, fcntl.F_DUPFD_CLOEXEC, 64)
        command = [*sys.argv[2:], sys.executable, str(Path(__file__).resolve()), str(fd)]
        try:
            p = subprocess.run(command, pass_fds=(fd,), capture_output=True, timeout=20)
        finally:
            os.close(fd)
        assert (p.returncode, p.stdout, p.stderr) == (0, b"", b""), p
    print("Capture, descriptor isolation, pipeline, output limit and timeout OK")
