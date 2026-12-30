"""Cross-check block charges, call multiplicity, rejected cycles and RV64 budget."""
from graphlib import CycleError
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "examples/kernel/riscv64"))
from loader_bound import check, costs, read_graph

cli = sys.argv[1]
with tempfile.TemporaryDirectory() as work:
    path = Path(work) / "cost.lsyn"
    path.write_text("""function inc(x: Int) -> Int:
    return x + 1

function branch(x: Int) -> Int:
    if x == 0:
        return inc(inc(x))
    return x

function indirect(fn: (Int) -> Int effects [], x: Int) -> Int:
    return fn(x)

function wrapper(x: Int) -> Int:
    return indirect(inc, x)

function loop(x: Int) -> Int:
    var i = 0
    while i < x:
        i += 1
    return i

function recurse(x: Int) -> Int:
    if x == 0:
        return 0
    return recurse(x - 1)
""")

    def graph(name):
        return read_graph(subprocess.check_output([cli, "step-graph", path, name], text=True, timeout=10))

    totals, depths = costs(graph("branch"), {})
    bound = totals[0]
    assert depths[0] == 2, depths
    for mode in ("run", "jit"):
        for n in (bound, bound - 1):
            p = subprocess.run([cli, mode, "--steps", str(n), path, "branch", "0"],
                               capture_output=True, timeout=10)
            if n == bound:
                assert not p.returncode and p.stdout.strip() == b"2", p
            else:
                assert p.returncode and b"execution step budget exhausted" in p.stderr, p
    for name in ("loop", "recurse"):
        try:
            costs(graph(name), {})
        except CycleError:
            pass
        else:
            raise AssertionError(f"unbounded {name} accepted")
    p = subprocess.run([cli, "step-graph", path, "wrapper"], capture_output=True, timeout=10)
    assert p.returncode and b"direct synchronous calls" in p.stderr and not p.stdout, p

check(cli)
