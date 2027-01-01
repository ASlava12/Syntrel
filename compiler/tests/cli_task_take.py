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
    boundary = fixture.with_name("task_boundary.lsyn")
    borrowed = fixture.with_name("task_borrow.lsyn")
    for program in (fixture, fixture.with_name("task_scalar_join.lsyn"), boundary, borrowed):
        run(cli, "start", program)
        run(cli, "start-jit", program)
        run(cli, "build", "-O2", program, app)
        run(app)
    src = Path(work) / "bad.lsyn"
    readers = borrowed.read_text()
    # Isolate trial from local(), which has a different peak.
    src.write_text(readers.split("function local():")[0])

    def check_budget(limit, position=None, charged=0, remaining=4):
        options = ("--blob-live-bytes", str(limit), src)
        run(cli, "build", "-O2", *options, app)
        for command in ((cli, "start", *options), (cli, "start-jit", *options), (app,)):
            err = run(*command, error="E_LIMIT" if position else None)
            if position:
                assert f"{src.name}:{position}\n" in err, err
                assert f"needs 5 logical bytes, {charged} charged, {remaining} remaining" in err, err

    check_budget(4, "24:25")  # Parent literal.
    check_budget(13, "18:39")  # First worker input.
    check_budget(14, "14:19", 5, 0)  # First worker body.
    check_budget(24, "6:16", 5)  # Second worker body.
    check_budget(25)
    # A scalar first worker leaves the second (lifted) worker short by one byte.
    src.write_text(readers.replace("trial(false)\ntrial(true)\n", "")
                   .replace("=> read(borrow parcel))", "=> 1)")
                   .replace("assert a == saved and", "assert a == 1 and"))
    check_budget(14, "38:34")

    for replacement in ("consume(take parcel)", 'consume(take parcel) + "!"', "parcel |> take consume"):
        src.write_text(readers.replace('read(borrow parcel) + "!"', replacement))
        err = run(cli, "check", src, error="E_ACCESS")
        assert "another task borrows this value until the group finishes" in err, err
        assert "conflicting place reserved here" in err and "=> read(borrow parcel)" in err, err
    # Two arguments of a single worker are checked before the sibling loan starts.
    same_call = readers.replace("function local():", """function both(borrow a: Message, take b: Message) -> Text:
    return a.body + b.body

function local():""")
    src.write_text(same_call.replace("read(borrow parcel))", "both(borrow parcel, take parcel))"))
    err = run(cli, "check", src, error="E_ACCESS")
    assert "another task" not in err and "conflicting place reserved here" in err, err
    for expression, message in [
        ("apply(f, n)", "task input cannot contain a callback"),
        ("f(n) + 1", "task input cannot contain a callback"),
        ("identity.get()", "task input cannot contain Shared"),
        ("(Shared(n), n)", "task result cannot contain Shared"),
        ("(inc, n)", "task result cannot contain a callback"),
    ]:
        src.write_text(boundary.read_text().replace("=> local(n)", "=> " + expression, 1))
        err = run(cli, "check", src, error="E_TASK")
        assert message in err and "<lambda:" not in err, err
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
        source.replace('    return Ok(a + b)\n', '    ignore x.data\n    return Ok(a + b)\n', 1),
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

    # Only the prefix through the first checked join is guaranteed to run.
    # A worker may use an already handled input anywhere in the group.
    helpers = source[source.index("function answer("):source.index("function check_results(")]
    helpers += source[source.index("function inspect_result("):source.index("function parent_cleanup(")]
    helpers += """function check_int(value: Int) -> Result[Int, Bool]:
    if value == 0:
        return Err(true)
    return Ok(value)

function checked_copy(value: Result[Int, Bool]) -> Result[Int, Bool]:
    return check_int(inspect_result(value))
"""
    for mode in ("take", "pipe", "value", "handled"):
        for mask in range(8):
            checked = [i for i in range(3) if mask & (1 << i)]
            for consumer in range(3):
                calls = ["1", "2", "3"]
                calls[consumer] = {
                    "take": "answer(take pending)",
                    "pipe": "(pending |> take answer)",
                    "value": "inspect_result(pending)",
                    "handled": "answer(take pending)",
                }[mode]
                for i in checked:
                    calls[i] = f"check_int({calls[i]})"
                if mode == "value" and consumer in checked:
                    calls[consumer] = "checked_copy(pending)"
                joins = [f"g.join(t{i})" + ("?" if i in checked else "") for i in range(3)]
                body = helpers + """function trial() -> Result[Int, Bool]:
    val pending: Result[Int, Bool] = Err(false)
"""
                if mode == "handled":
                    body += "    assert pending == Err(false)\n"
                body += "    val (a, b, c) = with val g = tasks.scope():\n"
                for i, call in enumerate(calls):
                    body += f"        val t{i} = g.spawn(() => {call})\n"
                body += "        (" + ", ".join(joins) + ")\n    return Ok(a + b + c)\n"
                src.write_text(body)
                if checked and consumer > checked[0] and mode != "handled":
                    err = run(cli, "check", src, error="E_MUST_USE")
                    assert "pending" in err, err
                    if mode != "value":
                        assert "plain joins" in err, err
                else:
                    p = subprocess.run([cli, "check", src], text=True, capture_output=True, timeout=20)
                    assert p.returncode == 0 and not p.stderr, (body, p)
