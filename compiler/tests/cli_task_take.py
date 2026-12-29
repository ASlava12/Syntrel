"""Ownership transfer into direct and lifted scoped workers."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixture = Path(__file__).parent / "fixtures" / "task_take.lsyn"
source = fixture.read_text()
base = source.split("function validate")[0]


def run(*args, error=None):
    p = subprocess.run(args, text=True, capture_output=True, timeout=40)
    assert p.returncode == int(error is not None) and not p.stdout, (args, p)
    assert (f"error[{error}]" in p.stderr if error else not p.stderr), (args, p)
    return p.stderr


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "app"
    run(cli, "start", fixture)
    run(cli, "start-jit", fixture)
    run(cli, "build", "-O2", fixture, app)
    run(app)
    src = Path(work) / "bad.lsyn"
    for first, second, code in [
        ("finish(take left)", "finish(take left)", "E_MOVE"),
        ("finish(take left)", "left.data", "E_MOVE"),
        ("left.data", "finish(take left)", "E_ACCESS"),
        ('left.data + "!"', 'finish(take left) + "!"', "E_ACCESS"),
        ("finish(take left) + left.data", "finish(take right)", "E_MOVE"),
        ("left |> take finish", "left.data", "E_MOVE"),
        ("left.data", "left |> finish(take it)", "E_ACCESS"),
        ("left |> finish(take it)", "left |> take finish", "E_MOVE"),
        ("(left |> take finish) + left.data", "finish(take right)", "E_MOVE"),
        ("finish(inout left)", "finish(take right)", "E_TASK"),
    ]:
        src.write_text(base.replace("finish(take right)", second).replace(
            "finish(take left)", first, 1))
        err = run(cli, "check", src, error=code)
        if code == "E_ACCESS":
            assert "conflicting place reserved here" in err, err
    for program in [
        base.replace("assert a", "ignore left.data\n    assert a"),
        base.replace("function check():\n    val left = Packet(\"left\")",
                     "function check(borrow left: Packet):").replace("\ncheck()", ""),
        source.replace(
            '    val right = Packet("b")', '    defer:\n        ignore left.data\n    val right = Packet("b")'),
    ]:
        src.write_text(program)
        run(cli, "check", src, error="E_MOVE")
    # Pipeline syntax must enforce the same parent-side restrictions as
    # a direct call, even when a worker propagates an error.
    for program in [
        source.replace('    return Ok(a + b)\n', '    ignore x.data\n    return Ok(a + b)\n'),
        source.replace('    assert c == "z"', '    ignore z.data'),
        source.replace('    assert d == 9', '    ignore result'),
        base.replace("function check():\n    val left = Packet(\"left\")",
                     "function check(borrow left: Packet):").replace("\ncheck()", "")
            .replace("finish(take left)", "left |> take finish"),
    ]:
        assert program != source and program != base
        src.write_text(program)
        run(cli, "check", src, error="E_MOVE")
    src.write_text("""@resource
struct Handle:
    id: Int
extend Handle:
    function close(take self: Self):
        pass
function finish(take h: Handle) -> Int:
    Handle.close(take h)
    return 1
function check():
    val left = Handle(1)
    val right = Handle(2)
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => finish(take left))
        val second = group.spawn(() => finish(take right))
        (group.join(first), group.join(second))
    assert a + b == 2
""")
    run(cli, "check", src, error="E_RESOURCE")

    # Capture happens before the worker evaluates the short-circuit.
    src.write_text(base.replace("finish(take left)", 'false and finish(take left) == ""')
                       .replace('assert a == "left!"', 'ignore left.data'))
    run(cli, "check", src, error="E_MOVE")

    src.write_text("""function read(take value: Shared[Int]) -> Int:
    return value.get()
function bad():
    val left = Shared(1)
    val right = Shared(2)
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => read(take left))
        val second = group.spawn(() => read(take right))
        (group.join(first), group.join(second))
    assert a + b == 3
""")
    run(cli, "check", src, error="E_TASK")
