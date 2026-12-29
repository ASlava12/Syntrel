"""Path-sensitive obligations for explicitly managed resources."""
from itertools import product
from pathlib import Path
import subprocess
import sys
import tempfile

cli, example = sys.argv[1:]
base = Path(example).read_text().split("function run_recording")[0]


def run(command, output="", code=None):
    p = subprocess.run(command, text=True, capture_output=True, timeout=25)
    if code:
        assert p.returncode == 1 and f"error[{code}]" in p.stderr and not p.stdout, (command, p)
    else:
        assert (p.returncode, p.stdout, p.stderr) == (0, output, ""), (command, p)
    return p.stderr


def modes(path, output):
    app = root / "app"
    run([cli, "build", path, app])
    for command in ([cli, "start", path], [cli, "start-jit", path], [app]):
        run(command, output)


fallible = '''@resource
struct Handle:
    name: Text

extend Handle:
    function close(take self: Self) -> Result[Unit, Text]:
        ignore stdout.write_line(self.name)
        if self.name == "bad":
            return Err("failed")
        return Ok(())
'''

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    source = root / "resource.lsyn"
    modes(example, "recording sample\nfinished sample\n")
    source.write_text(base + fallible + '''
function finish(name: Text) -> Result[Unit, Text]:
    val writer = Handle(name)
    Handle.close(take writer)?
    return Ok(())

function fail() -> Result[Unit, Text]:
    return Err("body")

function process_item(early: Bool) -> Result[Unit, Text]:
    val first = Recording("outer")
    defer:
        Recording.close(take first)
    val second = Recording("inner")
    if early:
        Recording.close(take second)
        return Ok(())
    with take second:
        fail()?
    return Ok(())

function route[T](take x: T) -> Option[T]:
    return Some(take x)

match process_item(true):
    case Ok(_):
        pass
    case Err(_):
        assert false
match process_item(false):
    case Err(error):
        assert error == "body"
    case Ok(_):
        assert false
val ticket = Recording("routed")
val pending = route(take ticket)
match take pending:
    case Some(value):
        Recording.close(take value)
    case None:
        pass
match finish("ok"):
    case Ok(_):
        pass
    case Err(_):
        assert false
match finish("bad"):
    case Ok(_):
        assert false
    case Err(error):
        assert error == "failed"
''')
    modes(source, "finished inner\nfinished outer\n" * 2 + "finished routed\nok\nbad\n")

    source.write_text(base + '''
struct Wrapper[T]:
    value: T

@resource
struct Lock[T]:
    id: T

extend[T] Lock[T]:
    function close(take self: Self):
        pass

function run():
    val lk = Lock(1)
    Lock.close(take lk)
    val recording = Recording("boxed")
    val box = Wrapper(take recording)
    match take box:
        case Wrapper(item):
            Recording.close(take item)
run()
''')
    modes(source, "finished boxed\n")
    for code, program in [
        ("E_RESOURCE", '''function pair(take first: Recording, take second: Recording):
    Recording.close(take first)
    Recording.close(take second)
function bad() -> Result[Unit, Text]:
    val first = Recording("x")
    pair(take first, take open_recording()?)
    return Ok(())'''),
        ("E_RESOURCE", '''struct Wrapper[T]:
    value: T
val box = Wrapper(Recording("x"))
match take box:
    case Wrapper(_):
        pass'''),
        ("E_RESOURCE", '''function bad(inout item: Recording):
    item = Recording("overwrite")'''),
        ("E_RESOURCE", 'val leaked = Recording("x")'),
        ("E_RESOURCE", 'ignore Recording("x")'),
        ("E_RESOURCE", 'val _ = Recording("x")'),
        ("E_RESOURCE", 'val (_, n) = (Recording("x"), 1)'),
        ("E_RESOURCE", 'var item = Recording("x")\nitem = Recording("y")\nRecording.close(take item)'),
        ("E_RESOURCE", 'function drop[T](take x: T):\n    pass\ndrop(take Recording("x"))'),
        ("E_RESOURCE", 'function bad(take x: Recording, flag: Bool):\n    if flag:\n        Recording.close(take x)'),
        ("E_RESOURCE", 'function bad() -> Result[Unit, Text]:\n    val a = Recording("x")\n    val b = open_recording()?\n    Recording.close(take a)\n    Recording.close(take b)\n    return Ok(())'),
        ("E_RESOURCE", 'match open_recording():\n    case Ok(_):\n        pass\n    case Err(_):\n        pass'),
        ("E_RESOURCE", 'match Recording("x"):\n    case Recording(name):\n        ignore name'),
        ("E_RESOURCE", 'var n = 0\nwhile n < 2:\n    val a = Recording("x")\n    n += 1\n    continue'),
        ("E_RESOURCE", 'while true:\n    val a = Recording("x")\n    break'),
        ("E_RESOURCE", 'function view(borrow a: Recording) -> Text:\n    return a.name\nignore view(Recording("x"))'),
        ("E_RESOURCE", 'ignore if true:\n    Recording("x")\nelse:\n    Recording("y")'),
        ("E_RESOURCE", '@resource\nstruct Bad:\n    pass\nextend Bad:\n    function close(take self: Self):\n        Bad.close(take self)'),
        ("E_RESOURCE", '@resource\nstruct Bad:\n    pass\nextend Bad:\n    function close(borrow self: Self):\n        pass'),
        ("E_MOVE", 'val a = Recording("x")\nRecording.close(take a)\nRecording.close(take a)'),
        ("E_COPY", 'val a = Recording("x")\nval b = a'),
        ("E_MUST_USE", 'val a = Handle("x")\nHandle.close(take a)'),
        ("E_ATTRIBUTE", '@resource\n@resource\nstruct Bad:\n    pass'),
        ("E_ATTRIBUTE", '@resource\nfunction f():\n    pass'),
    ]:
        source.write_text(base + fallible + program + "\n")
        try:
            run([cli, "check", source], code=code)
        except AssertionError:
            print(program)
            raise

    (root / "handles.lsyn").write_text('''module handles
@resource
public struct File:
    name: Text

extend File:
    function close(take self: Self):
        ignore stdout.write_line(self.name)
''')
    client = root / "client.lsyn"
    good = '''module client
from handles import File
@entry
function main() -> ExitStatus:
    val file = File("module")
    File.close(take file)
    return ExitStatus(0)
'''
    client.write_text(good)
    modes(client, "module\n")
    client.write_text(good.replace("    File.close(take file)\n", ""))
    run([cli, "check", client], code="E_RESOURCE")

    # A caller can close a returned owner. A process diagnostic cannot.
    failure = '''
function failed() -> Result[Unit, Recording]:
    return Err(Recording("owner"))
'''
    source.write_text(base + failure + '''
match failed():
    case Err(owner):
        Recording.close(take owner)
    case Ok(_):
        pass
''')
    modes(source, "finished owner\n")
    for body in [
        'failed()?',
        'stdout.write_line("before")?\nfailed()?',
        '@entry\nfunction main() -> Result[Unit, Recording]:\n    return failed()',
        '''enum Failure:
    Owner(value: Recording)

@entry
function main() -> Result[Unit, Failure]:
    return Err(Failure.Owner(Recording("owner")))''',
    ]:
        source.write_text(base + failure + body + "\n")
        run([cli, "check", source], code="E_RESOURCE")

    # The nearest typed do returns to a caller that can take ownership.
    source.write_text(base + failure + '''
val recovered = do -> Result[Unit, Recording]:
    failed()?
    Ok(())
match take recovered:
    case Err(owner):
        Recording.close(take owner)
    case Ok(_):
        pass
''')
    modes(source, "finished owner\n")

    # The parent retains the sole close obligation while both jobs borrow.
    # An Err from the first join cancels the long job. A fresh group must
    # still complete, and each name must appear exactly once in order.
    cleanup = Path(__file__).parent / "fixtures" / "task_resource_cleanup.lsyn"
    modes(cleanup, "failed\nsuccess\n")
    run([cli, "build", "-O2", cleanup, root / "optimized"])
    run([root / "optimized"], "failed\nsuccess\n")

    # Moving into either a direct or a lifted worker would leave the parent
    # without an owner if cancellation skips that worker entirely.
    for expr in ("consume(take h)", "consume(take h) + 1", "h |> take consume"):
        source.write_text(cleanup.read_text().split("function trial(")[0] + f"""
function consume(take h: Handle) -> UInt[64]:
    Handle.close(take h)
    return 1

function bad(fail: Bool) -> Result[UInt[64], Bool]:
    val h = Handle("owned")
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => attempt_other(fail))
        val second = group.spawn(() => {expr})
        (group.join(first)?, group.join(second))
    return Ok(a + b)

function attempt_other(fail: Bool) -> Result[UInt[64], Bool]:
    if fail:
        return Err(true)
    return Ok(0)
""")
        err = run([cli, "check", source], code="E_RESOURCE")
        assert "a task may be cancelled" in err, err
    # The source order of named arguments determines which temporary is
    # already live at ?. Only a reachable early exit can abandon it.
    fixture = Path(__file__).parent / "fixtures" / "resource_arguments.lsyn"
    output = ("attempt\nouter\nattempt\nacquire\ninner\nouter\n"
              + "acquire\ninner\nattempt\nouter\n" * 2)
    modes(fixture, output)
    run([cli, "build", "-O2", fixture, root / "optimized"])
    run([root / "optimized"], output)
    definitions = fixture.read_text().split("function ordered(")[0]
    calls = (
        ("finish", "h = take acquire()", "E_RESOURCE"),
        ("handle", "outcome = attempt(false)", "E_MUST_USE"),
    )
    switches = (False, True)
    for spec, operator, lhs, nested, first in product(
            calls, ("and", "or"), ("false", "true", "fail"), switches, switches):
        callee, argument, error = spec
        values = switches if lhs == "fail" else (lhs == "true",) * 2
        reaches = [value if operator == "and" else not value for value in values]
        expr = f"{lhs} {operator} attempt(fail)?"
        if nested:
            expr = f"identity({expr})"
        args = [argument, f"flag = {expr}"]
        if not first:
            args.reverse()
        call = f"    {callee}({', '.join(args)})"
        program = definitions + f"""function trial(fail: Bool) -> Result[Unit, Bool]:
    val outer = Handle("outer")
    defer:
        Handle.close(take outer)
{call}
    return Ok(())
"""
        if first and any(reaches):
            source.write_text(program)
            err = run([cli, "check", source], code=error)
            assert f":{call.index('?') + 1}\n" in err, err
            continue

        trace = []
        for fail, called in zip(switches, reaches):
            if called:
                trace.append("attempt")
            failed = fail and called
            if not failed:
                trace.extend(("acquire", "inner") if callee == "finish" else ("attempt",))
            trace.append("outer")
            expected = "Err(true)" if failed else "Ok(())"
            program += f"assert trial({str(fail).lower()}) == {expected}\n"
        source.write_text(program)
        run([cli, "start", source], "\n".join(trace) + "\n")

    pair = definitions + """function trial(fail: Bool) -> Result[Unit, Bool]:
    val (owner, flag) = (acquire(), false and attempt(fail)?)
    finish(flag, take owner)
    return Ok(())

assert trial(true) == Ok(())
"""
    source.write_text(pair)
    run([cli, "start", source], "acquire\ninner\n")
    source.write_text(pair.replace("false and", "true and"))
    run([cli, "check", source], code="E_RESOURCE")

    # The deferred branch must close exactly the resource still owned.
    source.write_text(definitions + """function release(flag: Bool, label: Text):
    val h = Handle(label)
    defer:
        if not flag:
            Handle.close(take h)
    if flag:
        Handle.close(take h)

release(true, "early")
release(false, "late")
""")
    modes(source, "early\nlate\n")
