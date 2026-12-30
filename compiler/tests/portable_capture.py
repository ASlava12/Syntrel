"""Run a cross-built Syntrel program with native, deterministic children."""
import errno
import os
if os.name != "nt":
    import fcntl
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def child(mode):
    if mode == "echo":
        assert sys.argv[3:] == ["two words", "", "$literal", 'a"b', "trail\\", "сова"]
        if os.name == "nt":
            import msvcrt
            try:
                fd = msvcrt.open_osfhandle(int(sys.argv[2]), os.O_RDONLY)
                assert os.fstat(fd).st_ino != int(os.environ["SYNTREL_PROBE_INODE"])
            except OSError:
                pass  # The handle number may also have been reused.
        else:
            try:
                os.fstat(int(sys.argv[2]))
            except OSError as error:
                assert error.errno == errno.EBADF
            else:
                raise AssertionError("inherited parent descriptor")
        sys.stdout.buffer.write(sys.stdin.buffer.read())
        sys.stderr.buffer.write(b"diagnostic")
        return 127
    if mode == "duplex":
        sys.stderr.buffer.write(b"x" * 8192)
        sys.stderr.buffer.flush()
        sys.stdout.buffer.write(sys.stdin.buffer.read())
        return 0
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
        if os.name == "nt":
            import msvcrt
            handle = msvcrt.get_osfhandle(inherited.fileno())
            os.set_handle_inheritable(handle, True)
            command = [*sys.argv[2:], sys.executable, str(Path(__file__).resolve()), str(handle)]
            env = dict(os.environ, SYNTREL_PROBE_INODE=str(os.fstat(inherited.fileno()).st_ino))
            p = subprocess.run(command, close_fds=False, env=env, capture_output=True, timeout=20)
        else:
            # Keep the probe away from the low descriptors used by pipes.
            fd = fcntl.fcntl(inherited, fcntl.F_DUPFD_CLOEXEC, 64)
            command = [*sys.argv[2:], sys.executable, str(Path(__file__).resolve()), str(fd)]
            try:
                p = subprocess.run(command, pass_fds=(fd,), capture_output=True, timeout=20)
            finally:
                os.close(fd)
        assert (p.returncode, p.stdout, p.stderr) == (0, b"", b""), p
    print("Capture, descriptor isolation, pipeline, output limit and timeout OK")
