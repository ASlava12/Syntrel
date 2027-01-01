"""Finite models distinguish closure, partial exploration, errors and witnesses."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
edge = Path(__file__).resolve().parents[2] / "examples/edge/models/lease.lsyn"


def run(*args, status=0):
    p = subprocess.run([cli, *args], text=True, capture_output=True, timeout=30)
    assert p.returncode == status, p
    return p.stdout + p.stderr


def model(file, name, *options, status=0):
    return run("prove", "--model", *options, file, name, status=status)


assert model(edge, "lease") == "proved in model (states: 164, transitions: 696, depth: 7)\n"
assert model(edge, "lease", "--depth", "7") == model(edge, "lease")
assert model(edge, "lease", "--depth", "6", status=2).startswith("bounded")
assert "unknown: state budget" in model(edge, "lease", "--states", "1", status=2)
sample = model(edge, "lease", "--sample", "20", status=2)
assert sample.startswith("sampled") and sample == model(edge, "lease", "--sample", "20", status=2)
for name, path in [("owner_only", [1, 4, 3, 1, 4]), ("partition", [1, 3, 0, 3, 0, 1, 3])]:
    trace = model(edge, name, status=1)
    assert f"counterexample (depth: {len(path)})\nchoices: {path}\n" in trace, trace
    assert trace.endswith('"publish 1"\n'), trace
    assert model(edge, name, "--depth", str(len(path)), status=1) == trace
    if name == "partition":
        assert trace.index("disconnect") < trace.index("expire") < trace.index("reconnect")
for mode in ("--both", "--aot"):
    assert "2 passed" in run("test", mode, edge)

with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "model.lsyn"
    source.write_text(r'''from std.verify import Node, Step, terminal
from std import net

function loop() -> List[Int]:
    return [1]

function loop_check(s: List[Int]) -> Node[List[Int]]:
    return Node(true, [Step("loop", [1]), Step("also loop", s)])

function fail() -> Int:
    return 0

function fail_check(n: Int) -> Node[Int]:
    if n == 0:
        return Node(true, [Step("long", 1), Step("short\npath", 2)])
    return Node(n != 2, [Step("last", 2)])

function start() -> Int:
    return 1

function start_check(n: Int) -> Node[Int]:
    return terminal::[Int](false)

function trap() -> Int:
    return 0

function trap_check(n: Int) -> Node[Int]:
    assert n != 0
    return terminal::[Int](true)

function clock() -> UInt[64]:
    return net.monotonic_ns()

function clock_check(n: UInt[64]) -> Node[UInt[64]]:
    return terminal::[UInt[64]](true)

function wrong() -> Int:
    return 0

function wrong_check(n: Int) -> Bool:
    return true
''')
    assert "states: 1, transitions: 2" in model(source, "loop", "--states", "1")
    assert "depth: 4" in model(source, "loop", "--sample", "4", "--states", "1", status=2)
    assert "choices: []" in model(source, "start", status=1)
    assert "choices: []" in model(source, "start", "--sample", "3", status=1)
    trace = model(source, "fail", status=1)
    assert 'choices: [1]' in trace and r'"short\npath"' in trace and "long" not in trace, trace
    assert "unknown: E_ASSERT" in model(source, "trap", status=2)
    for name in ("clock", "wrong"):
        assert "E_MODEL" in model(source, name, status=1)
    for opts in [("--depth", "1", "--sample", "1"), ("--session",), ("--states", "0")]:
        assert "E_ARGUMENT" in model(source, "loop", *opts, status=1)
    assert "E_ARGUMENT" in run("prove", "--depth", "1", source, "loop", status=1)
