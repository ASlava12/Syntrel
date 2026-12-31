"""Check wall-clock units and distinguish redirected stdin from a terminal."""
from pathlib import Path
import pty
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
