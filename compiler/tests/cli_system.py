"""Check wall-clock units and distinguish redirected stdin from a terminal."""
from pathlib import Path
import pty
import termios
import subprocess
import sys
import tempfile
import time
import os

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).parent / "fixtures/system_clock.lsyn"


def check(command, stdin, expected):
    before = time.time_ns() // 1_000_000
    output = subprocess.check_output(command, stdin=stdin, timeout=30)
    after = time.time_ns() // 1_000_000
    kind, stamp = output.splitlines()
    assert kind == expected, output
    assert before <= int(stamp) <= after, (before, output, after)


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "clock"
    subprocess.run([cli, "build", source, app], check=True, timeout=60)
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        check(command, subprocess.DEVNULL, b"redirected")
        master, slave = pty.openpty()
        try:
            check(command, slave, b"terminal")
        finally:
            os.close(slave)
            os.close(master)

    source = source.with_name("system_environment.lsyn").resolve()
    env = dict(os.environ, SYNTREL_TEST_EMPTY="", SYNTREL_TEST_VALUE="имя=🌱")
    env.pop("SYNTREL_TEST_MISSING", None)
    subprocess.run([cli, "build", source, app], check=True, timeout=60)
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        subprocess.run(command, env=env, check=True, timeout=30)

    source = source.with_name("system_private.lsyn").resolve()
    subprocess.run([cli, "build", source, app], check=True, timeout=60)
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        with tempfile.TemporaryDirectory() as cwd:
            (Path(cwd) / "ordinary").touch()
            subprocess.run(command, cwd=cwd, input=b"redirected\n", check=True, timeout=30)
            assert (Path(cwd) / "private").stat().st_mode & 0o777 == 0o700
        for line, expected in [("abc🌱Ж\x7f\n".encode(), b"ok\n"),
                               (b"partial\x03", b"cancel\n"), (b"\xff\n", b"cancel\n")]:
            master, slave = pty.openpty()
            original = termios.tcgetattr(slave)
            try:
                with subprocess.Popen(command, stdin=slave, stdout=subprocess.PIPE) as child:
                    try:
                        end = time.monotonic() + 15
                        while termios.tcgetattr(slave)[3] & termios.ECHO:
                            assert time.monotonic() < end and child.poll() is None
                            time.sleep(.01)
                        os.write(master, line)
                        assert child.communicate(timeout=10)[0] == expected
                        assert child.returncode == 0 and termios.tcgetattr(slave) == original
                    finally:
                        if child.poll() is None:
                            child.kill()
            finally:
                os.close(slave)
                os.close(master)

    source = source.with_name("system_directory.lsyn").resolve()
    root = Path(work) / "tree"
    root.mkdir()
    (root / "empty").mkdir()
    (root / "data.txt").touch()
    (root / "каталог").mkdir()
    (root / "alias").symlink_to("empty", target_is_directory=True)
    subprocess.run([cli, "build", source, app], check=True, timeout=60)
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        rows = subprocess.check_output(command, cwd=root, timeout=30).decode().splitlines()
        assert sorted(rows) == ["d empty", "d каталог", "f data.txt", "l alias"], rows
