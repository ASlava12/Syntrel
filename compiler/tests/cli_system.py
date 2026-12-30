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
