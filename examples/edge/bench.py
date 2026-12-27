"""Measure AOT dispatch, handler and counters, including process startup. No sockets."""
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

root = Path(__file__).resolve().parent
cli = Path(sys.argv[1]).resolve()
site = root / 'site.json'

def run(command, rounds):
    start = time.perf_counter()
    p = subprocess.run([*command, site, str(rounds)], capture_output=True, check=True, timeout=120)
    seconds = time.perf_counter() - start
    expected = (256 * rounds, 128 * rounds, 128 * rounds, 3328 * rounds)
    if tuple(map(int, p.stdout.split())) != expected or p.stderr:
        raise AssertionError((expected, p))
    return seconds

with tempfile.TemporaryDirectory() as work:
    app = Path(work) / 'edge'
    subprocess.run([cli, 'build', root, app], check=True, timeout=120)
    for mode in ('start', 'start-jit'):
        run([cli, mode, root], 1)
    run([app], 1)
    rounds = 1000
    samples = [run([app], rounds) for _ in range(5)]
    print('seconds', *[round(t, 4) for t in samples])
    print('median dispatches/s', round(512 * rounds / statistics.median(samples)))
