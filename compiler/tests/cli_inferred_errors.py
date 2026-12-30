"""Named error inference, closed boundaries and warm compilation."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

cli, example = sys.argv[1:]


def run(command, status=0, out="", err=""):
    p = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert (p.returncode, p.stdout, p.stderr) == (status, out, err), (command, p)


def reject(path, code):
    p = subprocess.run([cli, "check", path], capture_output=True, text=True, timeout=15)
    assert p.returncode == 1 and f"error[{code}]" in p.stderr and not p.stdout, p
    assert "<pending-error>" not in p.stderr, p
    return p.stderr


def check_session(source, app, changed_file, edits):
    process = subprocess.Popen([cli, "build", "--session", source, app], text=True,
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        for edit, reason, reuse in edits:
            if edit is not None:
                changed_file.write_text(edit)
                process.stdin.write("\n")
                process.stdin.flush()
            for line in process.stdout:
                assert not line.startswith("error["), line
                if line.startswith("AOT object "):
                    assert f"functions: {reuse} reused" in line, line
                    break
            else:
                raise AssertionError("session ended during edit")
            if reason is None:
                run([app])
            else:
                run([app], 1, err=f"error[E_ENTRY_ERR]: entry returned Err({reason})\n")
        process.communicate(":quit\n", timeout=10)
        assert process.returncode == 0
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    app = root / "note"
    note = root / "note.txt"
    run([cli, "build", example, app])
    for command in [[cli, "start", example], [cli, "start-jit", example], [app]]:
        note.unlink(missing_ok=True)
        run(command, 2, err="Usage: note PATH\n")
        run([*command, note], 1, err=f"Missing note: {note}\n")
        note.write_text("")
        run([*command, note], 1, err=f"Empty note: {note}\n")
        note.write_bytes(b"\xff")
        run([*command, note], 1, err=f"Cannot read note: {note}\n")
        note.write_text("Привет")
        run([*command, note], out="Привет\n")

    source = root / "program.lsyn"
    # The success constraint crosses '?'. The operand keeps its own
    # error until the local boundary has selected an exact match or tag.
    matrix = []
    values = [("Int", "5", "5"), ("Bool", "true", "true"), ("Text", '"hi"', '"hi"'),
              ("List[Int]", "[3,4]", "[3,4]"), ("Option[Int]", "null", "None")]
    errors = ["json.BindError", "Problem", "List[json.BindError]", "List[Problem]", None]
    for i, (kind, raw, expected) in enumerate(values):
        for j, error in enumerate(errors):
            target = f"Result[{kind}, {error}]" if error else f"Result[{kind}]"
            name = f"read{i}_{j}"
            matrix.append(f"""function {name}(raw: Text) -> {target}:
    return Ok(json.deserialize(raw)?)
assert {name}({json.dumps(raw)}) == Ok({expected})
assert match {name}("!"):
    case Err(_):
        true
    case Ok(_):
        false
""")
    source.write_text("""\
from std import json
enum Problem:
    Invalid(error: json.BindError)
    Reason(text: Text)
    Range(error: ConversionError)
function parse(raw: Text) -> Result[Int, Problem]:
    val n: Int = json.deserialize(raw)?
    return Ok(n)
function mapped(raw: Text) -> Result[Int, Problem]:
    return Ok(json.deserialize(raw).map_error(_ => "bad")?)
function collected(raw: Text) -> Result[Int, List[Problem]]:
    return Ok(json.deserialize(raw)?)
function inferred(raw: Text) -> Result[Int]:
    return Ok(json.deserialize(raw)?)
function small(n: Int) -> Result[UInt[8], Problem]:
    return Ok(n.try_as()?)
function accept[T,E](x: T, error: E) -> Result[T,E]:
    return Err(error)
function fail() -> Result[Int, Problem]:
    return Ok(accept(1, "failed")?)
function ok() -> Result[Int, Problem]:
    return Ok(Ok(3)?)
assert parse("42") == Ok(42)
assert mapped("true") == Err(Problem.Reason("bad"))
assert collected("3") == Ok(3)
assert inferred("4") == Ok(4)
assert small(256) == Err(Problem.Range(ConversionError.OutOfRange))
assert fail() == Err(Problem.Reason("failed"))
assert ok() == Ok(3)
val number: Int = json.deserialize("5")?
assert number == 5
assert match parse("true"):
    case Err(Problem.Invalid(_)):
        true
    case Ok(_) | Err(_):
        false
assert match collected("true"):
    case Err([Problem.Invalid(_)]):
        true
    case Ok(_) | Err(_):
        false
function local(raw: Text) -> Result[Int, Problem]:
    val result = do -> Result[Int, Problem]:
        Ok(json.deserialize(raw)?)
    return result
assert local("2") == Ok(2)
function ok_default[E]() -> Result[Int, E]:
    return Ok(5)
function via_default() -> Result[Int, Problem]:
    return Ok(ok_default()?)
assert via_default() == Ok(5)
function typed() -> Result[Int, UInt[8]]:
    return Ok(Err(45)?)
assert typed() == Err(45)
enum Issue:
    Code(value: Int)
function failed() -> Result[Int, Issue]:
    return Ok(Err(42)?)
function done() -> Result[Int, Issue]:
    val n = Ok(12)?
    return Ok(n)
assert failed() == Err(Issue.Code(42))
assert done() == Ok(12)
function optional(raw: Text) -> Result[Option[Int], Problem]:
    return Ok(Some(json.deserialize(raw)?))
function values(raw: Text) -> Result[List[Int], Problem]:
    var items: List[Int] = []
    items.append(json.deserialize(raw)?)
    return Ok(items)
assert optional("2") == Ok(Some(2))
assert values("3") == Ok([3])
val xs: Result[List[Option[Int]], json.BindError] = json.deserialize("[1,null,3]")
assert xs == Ok([Some(1), None, Some(3)])
""" + "".join(matrix))
    for mode in ("start", "start-jit"):
        run([cli, mode, source])
    checked = root / "propagated"
    subprocess.run([cli, "build", source, checked], check=True, timeout=30)
    run([checked])

    for target, reason in (("Text", "cannot propagate error type"),
                           ("Ambiguous", "both A and B match")):
        source.write_text(f"""\
from std import json
enum Ambiguous:
    A(e: json.BindError)
    B(e: json.BindError)
function parse(raw: Text) -> Result[Int, {target}]:
    return Ok(json.deserialize(raw)?)
""")
        message = reject(source, "E_PROPAGATE")
        assert reason in message and ":6:36" in message and ".map_error(" in message, message
        assert "$" not in message and "enclosing function returns" in message, message

    # Plain returns still demand the exact error type.
    source.write_text("""from std import json
function read(raw: Text) -> Result[Int, Text]:
    return json.deserialize(raw)
""")
    assert "cannot have expected type" in reject(source, "E_TYPE")
    source.write_text('''
function a(i: Int) -> Result[Int]:
    if i == 0:
        return Err("zero")
    return z(i)
function z(i: Int) -> Result[Int]:
    if i == 1:
        return Err(false)
    return Ok(i)
match a(1):
    case Err(Bool(reason)):
        assert not reason
    case _:
        assert false
match a(0):
    case Err(Text(reason)):
        assert reason == "zero"
    case _:
        assert false
match a(2):
    case Ok(value):
        assert value == 2
    case _:
        assert false

function even(n: Int) -> Result[Bool]:
    if n == 0:
        return Ok(true)
    return odd(n - 1)

function odd(n: Int) -> Result[Bool, Text]:
    if n == 0:
        return Ok(false)
    return even(n - 1)

assert even(4)?

function selected(ok: Bool) -> Result[Int]:
    return match ok:
        case true:
            Ok(7)
        case false:
            Err("bad")

function local() -> Result[Int]:
    val inner = do -> Result[Int, Bool]:
        Err(false)
    ignore inner
    return Ok(selected(true)?)

match local():
    case Ok(n):
        assert n == 7
    case Err(reason):
        assert reason == "bad"
''')
    run([cli, "build", source, app])
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        run(command)

    for code, invalid in [
        ("E_INFER", "function a() -> Result[Int]:\n    return Ok(1)"),
        ("E_INFER", "function a() -> Result[Int]:\n    return Ok(Ok(1)?)\nignore a()?"),
        ("E_INFER", "function a() -> Result[Int]:\n    return a()"),
        ("E_INFER", "function a() -> Result[Int]:\n    return b()\nfunction b() -> Result[Int]:\n    return a()"),
        ("E_TYPE", 'function a() -> Result[Int]:\n    return Ok("wrong")'),
        ("E_TYPE", 'function a() -> Result[Int]:\n    return 3'),
        ("E_TYPE", 'function a() -> Result[Int]:\n    return files.read_text("note")'),
        ("E_PROPAGATE", 'function a() -> Result[Int]:\n    return Err("message")\nfunction b() -> Result[Int, Bool]:\n    return Ok(a()?)'),
        ("E_RESOURCE", '''@resource
struct Handle:
    name: Text
extend Handle:
    function close(take self: Self):
        pass
@entry
function main() -> Result[Unit]:
    return Err(Handle("open"))'''),
    ]:
        source.write_text(invalid + "\n")
        reject(source, code)

    # None exits the nearest Option boundary with ordinary cleanup.
    source.write_text("""\
function take_one(inout n: Int, x: Option[Int]) -> Option[Int]:
    n += 1
    return x
function show(inout n: Int, x: Option[Int]) -> Option[Text]:
    defer:
        n += 10
    val item = take_one(inout n, x)?
    n += item
    return Some(f"got {item}")
function local(inout n: Int, x: Option[Int]) -> Result[Option[Int], Text]:
    val result = do -> Option[Int]:
        defer:
            n += 10
        val v = x?
        n += v
        Some(v)
    n += 100
    return Ok(result)
function flatten[T](x: Option[Option[T]]) -> Option[T]:
    return Some((x?)?)
function byte() -> Option[UInt[8]]:
    val n: UInt[8] = Some(42)?
    return Some(n)
function keep(x: Option[Int]) -> Option[Int]:
    return Some(x?)
const VALUE = keep(Some(2))
const MISSING = keep(None)
assert VALUE == Some(2)
assert MISSING == None
assert byte() == Some(42)
assert flatten(Some(Some(5))) == Some(5)
assert flatten::[Text](Some(None)) == None
assert flatten::[Int](None) == None
var n = 0
assert show(inout n, None) == None
assert n == 11
assert show(inout n, Some(3)) == Some("got 3")
assert n == 25
assert local(inout n, None) == Ok(None)
assert n == 135
assert local(inout n, Some(4)) == Ok(Some(4))
assert n == 249
function pipe(x: Option[Int]) -> Option[Int]:
    val n = x |> keep?
    val m: Int = n |> (v => Some(v + 1))?
    return Some(m)
assert pipe(Some(2)) == Some(3)
assert pipe(None) == None
function empty() -> Option[Int]:
    val n: Int = None?
    return Some(n)
assert empty() == None
function order(inout n: Int, x: Option[Int]) -> Option[Int]:
    defer:
        n = n * 10 + 1
    defer:
        n = n * 10 + 2
    val v = x?
    defer:
        n = n * 10 + 3
    return Some(v)
n = 0
assert order(inout n, None) == None
assert n == 21
n = 0
assert order(inout n, Some(4)) == Some(4)
assert n == 321
function scoped(x: Option[Int]) -> Result[Option[Int]]:
    val local_value = do -> Option[Int]:
        Some(x?)
    if local_value == None:
        return Err("missing")
    return Ok(local_value)
assert scoped(None) == Err("missing")
assert scoped(Some(1)) == Ok(Some(1))
function both(x: Option[Result[Int, Text]]) -> Option[Result[Int, Text]]:
    return Some(x?)
match both(Some(Err("why"))):
    case Some(r):
        assert r == Err("why")
    case None:
        assert false
match both(None):
    case Some(r):
        ignore r
        assert false
    case None:
        pass
function maybe_endpoint(args: List[Text]) -> Option[Text]:
    val service = args.get(0)?
    val ports = {"http": 80, "https": 443}
    val port = ports.get(service)?
    return Some(f"localhost:{port}")
assert maybe_endpoint([]) == None
assert maybe_endpoint(["other"]) == None
assert maybe_endpoint(["https"]) == Some("localhost:443")
val increment: (Option[Int]) -> Option[Int] effects [] = x => Some(x? + 1)
assert increment(None) == None
assert increment(Some(2)) == Some(3)
""")
    run([cli, "build", source, app])
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        run(command)

    for code, invalid in [
        ("E_MUST_USE", """function pending(x: Option[Int], y: Result[Int, Text]) -> Option[Int]:
    val v = x?
    ignore y
    return Some(v)"""),
        ("E_MUST_USE", """function ignored(x: Option[Result[Int, Text]]) -> Option[Int]:
    val pending = x?
    return Some(1)"""),
        ("E_CONTROL", """function cleanup(x: Option[Int]) -> Option[Int]:
    defer:
        val n = x?
    return Some(0)"""),
    ]:
        source.write_text(invalid + "\n")
        reject(source, code)

    # Open lambda results collect only their own propagated errors. The
    # callback and stage cases exercise both generic and immediate calls.
    source.write_text("""\
function parse(n: Int) -> Result[Int, Text]:
    if n < 0:
        return Err("negative")
    return Ok(n)
val x = 3 |> (n => Ok(parse(n)? + 1))
assert x == Ok(4)
function checked(n: Int) -> Result[Int, Bool]:
    if n == 0:
        return Err(false)
    return Ok(n)
function apply[T, U](x: T, f: (T) -> U effects []) -> U:
    return f(x)
val captured = 5
assert apply(-1, n => Ok(parse(n)? + captured)) == Err("negative")
assert apply(2, n => Ok(parse(n)? + captured)) == Ok(7)
assert apply(3, n => Ok(parse(n)? + parse(n)?)) == Ok(6)
match apply(-2, n => Ok(parse(n)? + checked(n)?)):
    case Err(Text(reason)):
        assert reason == "negative"
    case _:
        assert false
match 0 |> (n => Ok(checked(n)? + parse(n)?)):
    case Err(Bool(reason)):
        assert not reason
    case _:
        assert false
match apply(1, n => Ok(checked(n)? + parse(n)?)):
    case Ok(total):
        assert total == 2
    case _:
        assert false
function relay[T, U, E](x: T, f: (T) -> Result[U, E] effects []) -> Result[U, E]:
    return f(x)
match relay(0, n => Ok(parse(n)? + checked(n)?)):
    case Err(Bool(reason)):
        assert not reason
    case _:
        assert false
function combined(n: Int) -> Result[Int]:
    return Ok(parse(n)? + checked(n)?)
match apply(-2, n => Ok(combined(n)? + checked(n)?)):
    case Err(Text(reason)):
        assert reason == "negative"
    case _:
        assert false
function handled(n: Int) -> Int:
    return apply(n, v => Ok(checked(v)? + 1)).recover(_ => 100)
assert apply(0, n => Ok(parse(n)? + handled(n))) == Ok(100)
assert apply(0, n => Ok(parse(n)? + apply(n, v => Ok(checked(v)? + 1)).recover(_ => 100))) == Ok(100)
assert apply(2, n => parse(parse(n)?)) == Ok(2)
assert apply(-1, n => parse(parse(n)?)) == Err("negative")
const COUNT = 2 |> (n => Ok(parse(n)? + 1))
assert COUNT == Ok(3)
function add(n: Int) -> Int:
    return n + 1
assert (1 |> (n => Ok(add(n |> (v => parse(v))?)))) == Ok(2)
assert (1 |> (n => Some(add(n |> (v => Some(v))?)))) == Some(2)
assert (1 |> (n => Some(add(n |> (v => None)?)))) == None
assert (1 |> (n => Ok(add(n |> (v => Ok(checked(v)?))?)))) == Ok(2)
enum Problem:
    Input(message: Text)
    Flag(value: Bool)
function with_problem[T, U](x: T, f: (T) -> Result[U, Problem] effects []) -> Result[U, Problem]:
    return f(x)
assert with_problem(0, n => Ok(parse(n)? + checked(n)?)) == Err(Problem.Flag(false))
assert with_problem(-1, n => Ok(parse(n)? + checked(n)?)) == Err(Problem.Input("negative"))
function third(n: Int) -> Result[Int, Int]:
    if n == 4:
        return Err(17)
    return Ok(n)
match apply(-2, n => Ok(combined(n)? + third(n)?)):
    case Err(Text(reason)):
        assert reason == "negative"
    case _:
        assert false
match apply(4, n => Ok(combined(n)? + third(n)?)):
    case Err(Int(reason)):
        assert reason == 17
    case _:
        assert false
val left_first = apply(-2, n => Ok(parse(n)? + checked(n)?))
val right_first = apply(-2, n => Ok(checked(n)? + parse(n)?))
assert left_first == right_first
match apply(0, n => Ok(checked(n)? + parse(-1)?)):
    case Err(Bool(reason)):
        assert not reason
    case _:
        assert false
match apply(0, n => Ok(parse(-1)? + checked(n)?)):
    case Err(Text(reason)):
        assert reason == "negative"
    case _:
        assert false
""")
    run([cli, "build", source, app])
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        run(command)

    for payload in ("x? + read(n)?", "read(n)? + x?"):
        source.write_text(f"""function read(n: Int) -> Result[Int, Text]:
    return Ok(n)
val x: Option[Int] = None
val value = 2 |> (n => Ok({payload}))
""")
        message = reject(source, "E_PROPAGATE")
        assert "both Option and Result" in message and "other propagation in this lambda" in message, message

    # A fallible tail keeps its own success payload. Earlier ? exits can
    # broaden an open error slot, while compatible enums and lists survive.
    source.write_text("""\
from std import result
function parse(n: Int) -> Result[Int, Text]:
    if n < 0:
        return Err("negative")
    return Ok(n)
function checked(n: Int) -> Result[Int, Bool]:
    if n == 0:
        return Err(false)
    return Ok(n)
function apply[T, U](x: T, f: (T) -> U effects []) -> U:
    return f(x)
match -1 |> (n => checked(parse(n)?)):
    case Err(Text(reason)):
        assert reason == "negative"
    case _:
        assert false
match apply(0, n => checked(parse(n)?)):
    case Err(Bool(reason)):
        assert not reason
    case _:
        assert false
val x = 3 |> (n => checked(parse(n)?))
assert x == Ok(3)
val y = 3 |> (n => Ok(checked(parse(n)?)?))
assert y == Ok(3)
val a = apply(-1, n => checked(parse(n)?))
val b = apply(-1, n => Ok(checked(parse(n)?)?))
assert a == b
enum Problem:
    Input(reason: Text)
    Check(flag: Bool)
function wrap(n: Int) -> Result[Int, Problem]:
    return Ok(n)
assert apply(-1, n => wrap(parse(n)?)) == Err(Problem.Input("negative"))
function many(n: Int) -> Result[Int, List[Text]]:
    return Ok(n)
assert apply(-1, n => many(parse(n)?)) == Err(["negative"])
function third(n: Int) -> Result[Int, Int]:
    if n == 4:
        return Err(17)
    return Ok(n)
function combined(n: Int) -> Result[Int]:
    return checked(parse(n)?)
match apply(4, n => combined(third(n)?)):
    case Err(Int(reason)):
        assert reason == 17
    case _:
        assert false
match apply(-1, n => combined(third(n)?)):
    case Err(Text(reason)):
        assert reason == "negative"
    case _:
        assert false
match apply(0, n => third(combined(n)?)):
    case Err(Bool(reason)):
        assert not reason
    case _:
        assert false
function guarded(n: Int) -> Result[Text, Bool]:
    assert n != 0
    return Ok(f"value={n}")
match result.run(() => guarded(parse(-1)? + 1)):
    case Err(Text(reason)):
        assert reason == "negative"
    case _:
        assert false
const GOOD = result.run(() => guarded(parse(2)?))
assert GOOD == Ok("value=2")
function nested(n: Int) -> Result[Result[Int, Text], Bool]:
    return Ok(Err("inner"))
match apply(1, n => nested(parse(n)?)):
    case Ok(inner):
        assert inner == Err("inner")
    case Err(_):
        assert false
function stop(n: Int) -> Result[Int, Bool]:
    assert false
    return Ok(n)
match result.run(() => stop(parse(-1)?)):
    case Err(Text(reason)):
        assert reason == "negative"
    case _:
        assert false
match apply(-1, n => wrap(parse(n)? + third(n)?)):
    case Err(Text(reason)):
        assert reason == "negative"
    case _:
        assert false
match apply(4, n => wrap(parse(n)? + third(n)?)):
    case Err(Int(reason)):
        assert reason == 17
    case _:
        assert false
function flag(n: Int) -> Result[Int, Problem]:
    return Err(Problem.Check(false))
match apply(1, n => flag(parse(n)? + third(n)?)):
    case Err(Problem(Problem.Check(active))):
        assert not active
    case _:
        assert false
""")
    run([cli, "build", source, app])
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        run(command)

    # Recompile the actual suggested change at the same site, in both directions.
    optional = "Option[Result[Int, Text]]"
    fallible = "Result[Option[Int], Text]"
    for prefix, parameter, result, value, wrapper in [
        ("", f"item: {optional}", fallible, "item", "Ok"),
        ("", f"item: {fallible}", optional, "item", "Some"),
        ("from std import numbers\n", "args: List[Text]", "Result[Option[Int], numbers.IntParseError]",
         "args.get(0).map(numbers.parse_int)", "Ok"),
    ]:
        for propagated in (False, True):
            expr = f"{wrapper}({value}?)" if propagated else value
            body = f"{prefix}function read({parameter}) -> {result}:\n    return {expr}\n"
            source.write_text(body)
            diagnostic = reject(source, "E_PROPAGATE" if propagated else "E_TYPE")
            correction = ".transpose()?" if propagated else ".transpose()"
            assert f"Use {correction} to" in diagnostic and ".ok_or(" not in diagnostic, diagnostic
            fixed = expr.replace(value, value + ".transpose()")
            source.write_text(body.replace(f"return {expr}", f"return {fixed}"))
            subprocess.run([cli, "check", source], check=True, capture_output=True, timeout=15)

    body = f"""function consume(x: {fallible}) -> {fallible}:
    return x
function read(item: {optional}) -> {fallible}:
    return consume(item)
"""
    source.write_text(body)
    diagnostic = reject(source, "E_TYPE")
    assert "argument 'x'" in diagnostic and "Use .transpose() to" in diagnostic, diagnostic
    source.write_text(body.replace("consume(item)", "consume(item.transpose())"))
    subprocess.run([cli, "check", source], check=True, capture_output=True, timeout=15)

    # Propagating the inner error may require a list or a unique enum variant.
    for cause, compatible in [("Problem", True), ("List[Text]", True), ("Ambiguous", False)]:
        body = f"""enum Problem:
    Input(reason: Text)
enum Ambiguous:
    Left(reason: Text)
    Right(reason: Text)
function read(item: {optional}) -> Result[Option[Int], {cause}]:
    return Ok(item?)
"""
        source.write_text(body)
        diagnostic = reject(source, "E_PROPAGATE")
        assert (".transpose()?" in diagnostic) == compatible, diagnostic
        source.write_text(body.replace("item?", "item.transpose()?"))
        if compatible:
            subprocess.run([cli, "check", source], check=True, capture_output=True, timeout=15)
        else:
            assert "ambiguous" in reject(source, "E_PROPAGATE")

    for target, expr in [("Option[Bool], Text", "item?"), ("Option[Int], Bool", "item?"),
                         ("Int, Text", "item? + 1")]:
        source.write_text(f"function read(item: {optional}) -> Result[{target}]:\n    return Ok({expr})\n")
        diagnostic = reject(source, "E_PROPAGATE")
        assert "match" in diagnostic and ".transpose()" not in diagnostic, diagnostic

    # A correction for ? must be legal at the nearest return boundary.
    for body, want, avoid in [
        ("""function parse(n: Int) -> Result[Int, Text]:
    if n < 0:
        return Err("negative")
    return Ok(n)
function checked(n: Int) -> Result[Int, Bool]:
    if n == 0:
        return Err(false)
    return Ok(n)
function apply[U](f: (Int) -> Result[U, Bool] effects []) -> Result[U, Bool]:
    return f(1)
val x = apply(n => checked(parse(n)?))""",
         ("cannot propagate error type Text into Bool", ".map_error("), "Unit"),
        ("""enum Ambiguous:
    Left(reason: Text)
    Right(reason: Text)
function parse(n: Int) -> Result[Int, Text]:
    return Ok(n)
function finish(n: Int) -> Result[Int, Ambiguous]:
    return Ok(n)
val x = 1 |> (n => finish(parse(n)?))""",
         ("ambiguous error Text", "both Left and Right", ".map_error("), "Unit"),
        ("""function read(n: Int) -> Result[Int, Text]:
    return Ok(n)
val x = 1 |> (n => Ok::[Int, Bool](read(n)?))""",
         ("cannot propagate error type Text into Bool", ".map_error("), "Unit"),
        ("""from std import iter, list
val xs: List[Option[Int]] = [Some(1), None, Some(3)]
val ys = iter.filter_map(xs, x => x? + 1)
assert list.collect(ys) == [2, 4]""",
         ("lambda to return Option, found Int", "Some(value)", "lambda result inferred here", ":3:36"), "Unit"),
        ("""from std import iter, list
function read(n: Int) -> Result[Int, Text]:
    return Ok(n)
val xs = iter.filter_map([1, 2], x => Some(read(x)? + 1))""",
         ("requires Option, not Result", "Handle Ok and Err", "lambda must return Option"), "Unit"),
        ("""from std import list
function result(x: Int) -> Result[Int, Text]:
    return Ok(x)
val ys = list.map([Some(1),None], x => result(x?))""",
         ("lambda to return Option, found Result[Int, Text]", "lambda result inferred here"), "Unit"),
        ("""function read(x: Result[Int, Text]) -> Option[Int]:
    return Some(x?)""", ("requires Option", "Handle Ok and Err", ".ok()?", "enclosing function returns Option[Int]"), ".ok_or("),
        ("""from std import iter, text
var fields = text.split_whitespace("Alice 25 Berlin")
val name = iter.next(inout fields)?""",
         ("Option[Text] at script level", ".ok_or(error)?", "do -> Option[T]:", ":3:35"), "REPL cell"),
        ("""val x = do -> Result[Int, Text]:
    Ok(Some(1)?)""", ("nearest do block returns Result[Int, Text]", ".ok_or(error)?"), "at script level"),
        ("""val x: Option[Result[Int, Text]] = Some(Ok(1))
val y: Option[Int] = x?""", (".transpose()?",), "at script level"),
        ("""function read(x: Option[Int]) -> Result[Int, Text]:
    return Ok(x?)""", (".ok_or(error)?", ".ok_or_else", "enclosing function returns Result[Int, Text]", ":1:1"), "value_or_else"),
        ("""function read(x: Option[Int]) -> Result[Int]:
    return Ok(x?)""", ("Choose an error for None",), "enclosing function returns"),
        ("""function read(x: Option[Int]) -> Int:
    return x?""", (".value_or_else", "enclosing function returns Int"), ".ok_or("),
        ("""function read(x: Option[Int]) -> Result[Int, Text]:
    val n = do -> Int:
        x?
    return Ok(n)""", ("nearest do block returns Int", ":2:13", ".value_or_else"), ".ok_or("),
        ("""function read(x: Option[Int]) -> Int:
    val n = do -> Result[Int, Bool]:
        Ok(x?)
    return n.recover(_ => 0)""", ("nearest do block returns Result[Int, Bool]", ".ok_or(error)?"), ".value_or_else"),
        ("""function read(x: Result[Int, Bool]) -> Result[Int, Text]:
    return Ok(x?)""", ("cannot propagate error type Bool into Text", ".map_error(", "enclosing function returns Result[Int, Text]"), ".ok_or("),
        ("""function read(x: Int) -> Result[Int, Text]:
    return Ok(x?)""", ("requires Result, not Int",), ".ok_or("),
    ]:
        source.write_text(body + "\n")
        diagnostic = reject(source, "E_PROPAGATE")
        assert all(part in diagnostic for part in want) and avoid not in diagnostic, diagnostic
    source.write_text("""function read(x: Result[Int, Text]) -> Result[Int, Text]:
    val n = x |> (value => value?)
    return Ok(n)
""")
    message = reject(source, "E_INFER")
    assert "lambda uses local '?'" in message and "Return Ok(value)" in message, message

    # The read-only lookup of a public error goes through module aliases.
    lib = root / "lib.lsyn"
    lib.write_text('''module lib
public struct Broken:
    code: Int
public function value(ok: Bool) -> Result[Int]:
    if not ok:
        return Err(Broken(3))
    return Err(false)
''')
    source.write_text('''module program
from lib import value, Broken
@entry
function main():
    match value(false):
        case Err(Broken(reason)):
            assert reason.code == 3
        case Err(Bool(_)):
            assert false
        case Ok(_):
            assert false
''')
    run([cli, "build", source, app])
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        run(command)

    # Publishing a new inferred signature invalidates callers transitively.
    lib.write_text('''module lib
struct Secret:
    code: Int
public function value() -> Result[Int]:
    return Err(Secret(1))
''')
    source.write_text('''module program
from lib import value
function forward() -> Result[Int]:
    return value()
@entry
function main() -> Result[Unit]:
    ignore forward()?
    return Ok(())
''')
    reject(source, "E_VISIBILITY")
    original = lib.read_text().replace("struct Secret", "public struct Secret")
    lib.write_text(original)
    check_session(source, app, lib, [
        (None, "lib::Secret", 0),
        (original, "lib::Secret", 3),
        (original.replace("Secret(1)", "Secret(2)"), "lib::Secret", 2),
        (original.replace("Secret(1)", "false"), "Bool", 0),
        (original, "lib::Secret", 0),
    ])


# REPL snapshots keep a concrete declaration after a failed invocation.
for options in ([], ["--jit"]):
    cell = subprocess.run([cli, "repl", *options], input='''function read_number(good: Bool) -> Result[Int]:
    if not good:
        return Err("failed")
    return Ok(42)

read_number(true)
read_number(false)
read_number(false)?
read_number(true)?
:quit
''', text=True, capture_output=True, timeout=20)
    assert cell.returncode == 1 and 'error[E_REPL_RESULT]: "failed"' in cell.stderr, cell
    assert cell.stdout.splitlines() == [
        "Result[Int, Text].Ok(value = 42)",
        'Result[Int, Text].Err(error = "failed")',
        "42",
    ], cell

# A receiver can depend on a later associated function. Its postcondition
# sees the concrete result and parameters, without body-local bindings.
with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "methods.lsyn"
    app = Path(work) / "methods"
    methods = Path(example).with_name("method_errors.lsyn").read_text()
    interface = '''
interface Fetch[E]:
    function read(self: Self) -> Result[Int, E]

struct Sensor:
    value: Int

impl Fetch[Text] for Sensor:
    function read(self: Self) -> Result[Int]:
        return Ok(self.value)

assert Sensor(42).read()? == 42
'''
    for program in (methods, interface):
        source.write_text(program)
        run([cli, "build", source, app])
        for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
            run(command)
    source.write_text(methods.replace("return Ok(value)", "return Ok(-1)"))
    run([cli, "build", source, app])
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        p = subprocess.run(command, capture_output=True, text=True, timeout=15)
        assert p.returncode == 1 and "error[E_POSTCONDITION]" in p.stderr, p
    source.write_text(methods.replace("ensures valid(result)", "ensures hidden\n        val hidden = true"))
    reject(source, "E_NAME")
    source.write_text(methods.replace("return Gauge.validate(self.value)", "return self.read()"))
    reject(source, "E_INFER")

# Contract substitution must precede inspecting the return type. R itself
# can become a Result after substituting the interface arguments.
with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "generic.lsyn"
    app = Path(work) / "generic"
    generic = Path(example).with_name("generic_method_errors.lsyn").read_text()
    indirect = '''
interface Value[R]:
    function read(self: Self) -> R
struct Channel[T]:
    value: T
impl[T] Value[Result[T, Text]] for Channel[T]:
    function read(self: Self) -> Result[T]:
        return Ok(self.value)
assert Channel(42).read()? == 42
'''
    for program in (generic, indirect):
        source.write_text(program)
        run([cli, "build", source, app])
        for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
            run(command)
    for code, program in [
        ("E_INTERFACE", generic.replace(" -> Result[T]:", " -> Result[Int]:")),
        ("E_TYPE", generic.replace("Err(self.error)", "Err(false)")),
        ("E_INTERFACE", indirect.replace("Value[Result[T, Text]]", "Value[T]")),
        ("E_INFER", indirect.replace("impl[T] Value[Result[T, Text]] for", "extend[T]")),
    ]:
        source.write_text(program)
        reject(source, code)

    # Only the contract changes. The implementation and both callers retain their text.
    original = '''interface Read[E]:
    function read(self: Self) -> Result[Int, E]
struct Gauge[T]:
    reason: T
impl[T] Read[Text] for Gauge[T]:
    function read(self: Self) -> Result[Int]:
        return Ok(42)
function measure() -> Result[Int]:
    return Gauge(1).read()
@entry
function main() -> Result[Unit]:
    assert measure()? == 42
    return Ok(())
'''
    changed = original.replace("Read[Text]", "Read[Bool]")
    source.write_text(original)
    check_session(source, app, source, [
        (None, None, 0),
        (changed, None, 0),
        (changed, None, 3),
        (original, None, 0),
    ])

    # Substituted error types must obey the public owner's visibility.
    lib = Path(work) / "lib.lsyn"
    source = Path(work) / "program.lsyn"
    lib.write_text('''module lib
public interface Fetch[T, E]:
    function read(self: Self) -> Result[T, E]
struct Fault:
    code: Int
public struct Meter[T]:
    value: T
impl[T] Fetch[T, Fault] for Meter[T]:
    function read(self: Self) -> Result[T]:
        return Err(Fault(7))
''')
    source.write_text('''module program
from lib import Meter
@entry
function main() -> Result[Unit]:
    ignore Meter(42).read()?
    return Ok(())
''')
    reject(source, "E_VISIBILITY")
    lib.write_text(lib.read_text().replace("struct Fault", "public struct Fault"))
    run([cli, "build", source, app])
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        run(command, 1, err="error[E_ENTRY_ERR]: entry returned Err(lib::Fault)\n")

# Errors are inferred independently per specialization, also for method
# owners, higher-order calls, and unions built from multiple invocations.
with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "specialized.lsyn"
    app = Path(work) / "specialized"
    example_program = Path(example).with_name("specialized_errors.lsyn").read_text()
    union = '''function require[T](ok: Bool, reason: T) -> Result[Int]:
    if not ok:
        return Err(reason)
    return Ok(1)
function pair[A, B](a: A, b: B) -> Result[Int]:
    val first = require(true, a)?
    return require(false, b)
match pair("offline", 7):
    case Err(Int(code)):
        assert code == 7
    case Err(Text(_)):
        assert false
    case Ok(_):
        assert false
'''
    ref = '''function bad[T](v: T) -> Result[Int]:
    return Err(v)
val callback: (Text) -> Result[Int, Text] effects [] = bad
match callback("x"):
    case Err(reason):
        assert reason == "x"
    case Ok(_):
        assert false
'''
    cycle = '''function one[T](v: T) -> Result[Int]:
    return two(v)
function two[T](v: T) -> Result[Int]:
    return one(v)
ignore one(1)?
'''
    warm = '''function sample[T](value: T) -> Result[T]:
    if value == 0:
        return Err("zero")
    return Ok(value)
function measure() -> Result[Int]:
    return sample(1)
@entry
function main() -> Result[Unit]:
    assert measure()? == 1
    return Ok(())
'''
    for program in (example_program, union, ref, warm):
        source.write_text(program)
        run([cli, "build", source, app])
        for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
            run(command)

    for code, program in [
        ("E_INFER", cycle),
        ("E_TYPE", ref.replace("Int, Text", "Int, Bool")),
        ("E_TYPE", example_program.replace("good: Result[Int, Text]", "good: Result[Int, Bool]")),
        ("E_INFER", warm.replace('return Err("zero")', 'return Ok(value)')),
    ]:
        source.write_text(program)
        reject(source, code)

    # Editing only the error payload leaves the inferred signature intact.
    source.write_text(warm)
    check_session(source, app, source, [
        (None, None, 0),
        (warm, None, 3),
        (warm.replace('"zero"', '"none"'), None, 2),
        (warm.replace('"zero"', 'false'), None, 0),
        (warm, None, 0),
    ])

for options in ([], ["--jit"]):
    cell = subprocess.run([cli, "repl", *options], input='''function bad[T](value: T) -> Result[Int]:
    return Err(value)

bad(42)
bad("failure")
bad(3)
:quit
''', text=True, capture_output=True, timeout=20)
    assert cell.returncode == 0 and not cell.stderr, cell
    assert cell.stdout.splitlines() == [
        "Result[Int, Int].Err(error = 42)",
        'Result[Int, Text].Err(error = "failure")',
        "Result[Int, Int].Err(error = 3)",
    ], cell

# A generic API may return a private type supplied by the caller, but it
# must not reveal a private declaration from its own module.
with tempfile.TemporaryDirectory() as work:
    lib = Path(work) / "lib.lsyn"
    source = Path(work) / "program.lsyn"
    lib.write_text('''module lib
struct Secret:
    code: Int
public function fail[T](value: T) -> Result[Int]:
    return Err(Secret(1))
''')
    source.write_text('''module program
from lib import fail
struct Local:
    code: Int
@entry
function main() -> Result[Unit]:
    ignore fail(Local(42))?
    return Ok(())
''')
    reject(source, "E_VISIBILITY")
    lib.write_text(lib.read_text().replace("Secret(1)", "value"))
    run([cli, "start", source], 1, err="error[E_ENTRY_ERR]: entry returned Err(program::Local)\n")


# When a later specialization is lowered early, keep its closure contiguous
# with the owner in both the MIR cache and the AOT function list.
with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "bundle.lsyn"
    app = Path(work) / "bundle"
    original = '''function top() -> Result[Int]:
    return middle("offline", true)

function middle[T](reason: T, ready: Bool) -> Result[Int]:
    val n = check_ready(reason, ready)?
    val add: (Int) -> Int effects [] = x => x + n
    return Ok(add(2))

function check_ready[T](reason: T, ready: Bool) -> Result[Int]:
    if not ready:
        return Err(reason)
    return Ok(40)

function unrelated() -> Int:
    return 17

@entry
function main() -> Result[Unit]:
    assert top()? == 42
    assert unrelated() == 17
    return Ok(())
'''
    source.write_text(original)
    for command in [[cli, "start", source], [cli, "start-jit", source]]:
        run(command)
    changed = original.replace("x + n", "x + n + 1").replace("== 42", "== 43")
    check_session(source, app, source, [
        (None, None, 0),
        (original, None, 6),
        (changed, None, 4),
        (original, None, 4),
    ])

# The same user-facing union spelling is used in diagnostics and both REPLs.
choice = '''function choose(flag: Bool) -> Result[Int]:
    if flag:
        return Err("message")
    return Err(42)

'''
for options in ([], ["--jit"]):
    cell = subprocess.run([cli, "repl", *options], input=choice+'choose(true)\nchoose(false)\n:quit\n',
                          text=True, capture_output=True, timeout=20)
    assert cell.returncode == 0 and not cell.stderr, cell
    assert cell.stdout.splitlines() == [
        'Result[Int, Int | Text].Err(error = Text("message"))',
        'Result[Int, Int | Text].Err(error = Int(42))',
    ], cell

with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "choice.lsyn"
    source.write_text(choice+"val value: Result[Int, Text] = choose(true)\nignore value\n")
    failed = subprocess.run([cli, "check", source], text=True, capture_output=True, timeout=15)
    assert failed.returncode == 1 and "found Result[Int, Int | Text]" in failed.stderr, failed
    assert "<errors>" not in failed.stderr, failed

# Specialization can introduce more than two matching error variants.
with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "wrap.lsyn"
    app = Path(work) / "wrap"
    program = """enum Failure[T]:
    Read(detail: Text)
    Write(detail: T)
    Close(detail: T)
    Other(code: Int, detail: Text)

function read() -> Result[Int, Text]:
    return Err("original")

function wrapped() -> Result[Int, Failure[Bool]]:
    return Ok(read()?)

assert match wrapped():
    case Err(Failure.Read(detail)):
        detail == "original"
    case Ok(_) | Err(_):
        false
"""
    source.write_text(program)
    for mode in ("start", "start-jit"):
        run([cli, mode, source])
    run([cli, "build", source, app])
    run([app])
    ambiguous = program.replace("Failure[Bool]", "Failure[Text]")
    source.write_text(ambiguous)
    message = reject(source, "E_PROPAGATE")
    assert "Read, Write and Close match" in message and ".map_error(" in message and "enclosing function" in message, message
    source.write_text(ambiguous.replace("read()?", "read().map_error(cause => Failure::[Text].Read(cause))?"))
    run([cli, "start", source])

    save = """function save() -> Result[Unit, Bool]:
    return Err(false)
"""
    caller = """function work() -> Result[Int, Bool]:
    save()
    return Ok(42)
"""
    source.write_text(save + caller)
    assert "Append ? to propagate errors of type Bool" in reject(source, "E_MUST_USE")
    source.write_text(save + caller.replace("save()", "save()?") + "assert work() == Err(false)\n")
    for mode in ("start", "start-jit"):
        run([cli, mode, source])
    for body in [
        caller.replace("Int, Bool", "Int, Text"),
        caller.replace("    save()", "    defer:\n        save()"),
        """function work() -> Result[Int, Bool]:
    val local = do -> Result[Int, Text]:
        save()
        Ok(42)
    ignore local
    return Ok(1)
""",
    ]:
        source.write_text(save + body)
        msg = reject(source, "E_MUST_USE")
        assert "match" in msg and "Append ?" not in msg, msg

    # A missing ? can itself prevent inference. Keep the error explicit and
    # identify the statement, including when there are no other error sites.
    inferred = caller.replace("Result[Int, Bool]", "Result[Int]")
    source.write_text(save + inferred)
    msg = reject(source, "E_INFER")
    assert "Append ? to propagate errors of type Bool" in msg and ":4:5" in msg, msg
    source.write_text(save + inferred.replace("save()", "save()?") + "assert work() == Err(false)\n")
    run([cli, "start", source])
    source.write_text(save + inferred.replace("    save()", "    defer:\n        save()"))
    assert "Append ?" not in reject(source, "E_INFER")
    source.write_text('console.write_line("hello")\n')
    assert "Append ? to propagate errors of type ConsoleError" in reject(source, "E_MUST_USE")
    source.write_text('console.write_line("hello")?\n')
    run([cli, "start", source], out="hello\n")
