"""Noncopyable values across constructors, specialization and module boundaries."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, example = sys.argv[1:]
base = Path(example).read_text()
header = base.split("function run():")[0]


def run(command, output="", code=None):
    p = subprocess.run(command, text=True, capture_output=True, timeout=25)
    if code:
        assert p.returncode == 1 and f"error[{code}]" in p.stderr and not p.stdout, (command, p)
    else:
        assert (p.returncode, p.stdout, p.stderr) == (0, output, ""), (command, p)
    return p.stderr


def modes(source, output):
    app = root / "app"
    run([cli, "build", source, app])
    for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
        run(command, output)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    source = root / "test.lsyn"
    modes(example, "running report\nclosed report\n")
    source.write_text(header + '''
function checked(take ticket: Ticket) -> Result[Ticket, Text]:
    return Ok(take ticket)

function work(flag: Bool):
    var owner = if flag:
        Ticket("first")
    else:
        Ticket("other")
    val moved = take owner
    owner = Ticket("second")
    val boxed = checked(take moved)
    match take boxed:
        case Ok(item):
            with take item:
                pass
        case Err(_):
            assert false
    with take owner:
        pass

work(true)
''')
    modes(source, "closed first\nclosed second\n")
    generic = """@noncopyable
struct Key[T]:
    value: T

function reset(inout key: Key[Text]):
    key = Key("new")

"""
    source.write_text(header + generic + """
function trial():
    var key = Key("old")
    reset(inout key)
    assert key.value == "new"
    val result = forward(take key)
    assert result.value == "new"

trial()
""")
    modes(source, "")
    for code, program in [
        ("E_COPY", generic + 'val key = Key(5)\nval duplicate = key'),
        ("E_COPY", '''val saved = Some(Ticket("x"))
match take saved:
    case Some(ticket) if ticket.label == "x":
        pass
    case _:
        pass'''),
        ("E_COPY", 'val a = Ticket("x")\nval b = a'),
        ("E_COPY", 'val a = Ticket("x")\nval b = Envelope(a)'),
        ("E_COPY", 'val a = Envelope(Ticket("x"))\nval b = a'),
        ("E_COPY", 'val a = Envelope(Ticket("x"))\nval b = a.item'),
        ("E_COPY", 'val a = (Ticket("x"), true)\nval b = a'),
        ("E_COPY", 'val a = Some(Ticket("x"))\nmatch a:\n    case Some(_):\n        pass\n    case None:\n        pass'),
        ("E_COPY", 'function clone[T](borrow x: T) -> T:\n    return x\nval bad = clone(Ticket("x"))'),
        ("E_COPY", 'function echo(x: Ticket):\n    pass\nval a = Ticket("x")\necho(a)'),
        ("E_COPY", 'val a = Ticket("x")\nval later: () -> Text effects [] = () => a.label'),
        ("E_COPY", 'val a = Shared(Ticket("x"))'),
        ("E_COPY", 'val a = [Ticket("x")]'),
        ("E_COPY", 'val a: List[Ticket] = []'),
        ("E_MOVE", 'val a = Ticket("x")\nval b = Envelope(take a)\nignore label(a)'),
        ("E_MOVE", 'val a = Some(Ticket("x"))\nmatch take a:\n    case _:\n        pass\nmatch take a:\n    case _:\n        pass'),
        ("E_MOVE", 'function bad(borrow a: Ticket) -> Option[Ticket]:\n    return Some(take a)'),
        ("E_ATTRIBUTE", '@noncopyable\nfunction f():\n    pass'),
        ("E_ATTRIBUTE", '@noncopyable\n@noncopyable\nstruct Bad:\n    pass'),
    ]:
        source.write_text(header + program + "\n")
        try:
            run([cli, "check", source], code=code)
        except AssertionError:
            print(program)
            raise

    (root / "tokens.lsyn").write_text('''module tokens
@noncopyable
public struct Key:
    number: Int
''')
    source.write_text('''module test
from tokens import Key
function bad(borrow key: Key) -> Key:
    return key
''')
    run([cli, "check", source], code="E_COPY")

    closures = Path(__file__).parent / "fixtures" / "closure_ownership.lsyn"
    modes(closures, "")
    declarations = closures.read_text().split("function saved(")[0]
    for mode in ("borrow", "inout", "take"):
        for result, body in (("Read", "() => key.value"), ("Make", "() => () => key.value")):
            source.write_text(declarations + f"""function bad({mode} key: Key) -> {result}:
    return {body}
""")
            err = run([cli, "check", source], code="E_COPY")
            assert "closure cannot capture noncopyable Key" in err, err
            assert "closure created here" in err and "Save the copyable data" in err, err

    for result, prefix in (("Read", "() =>"), ("Make", "() => () =>")):
        source.write_text(declarations + f"""function bad() -> {result}:
    val n = 7
    val moved = take n
    return {prefix} n
""")
        run([cli, "check", source], code="E_MOVE")
        source.write_text(declarations + f"""function unwrap(x: Result[Int, Bool]) -> Int:
    ignore x
    return 7

function bad() -> {result}:
    val n: Result[Int, Bool] = Ok(7)
    return {prefix} unwrap(n)
""")
        run([cli, "check", source], code="E_MUST_USE")
