"""Named error inference, closed boundaries and warm compilation."""
from pathlib import Path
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

    source = root / "program.lang"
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

    # A correction for ? must be legal at the nearest return boundary.
    for body, want, avoid in [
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
    assert "lambda uses local '?'" in reject(source, "E_INFER")

    # The read-only lookup of a public error goes through module aliases.
    lib = root / "lib.lang"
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
    source = Path(work) / "methods.lang"
    app = Path(work) / "methods"
    methods = Path(example).with_name("method_errors.lang").read_text()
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
    source = Path(work) / "generic.lang"
    app = Path(work) / "generic"
    generic = Path(example).with_name("generic_method_errors.lang").read_text()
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
    lib = Path(work) / "lib.lang"
    source = Path(work) / "program.lang"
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
    source = Path(work) / "specialized.lang"
    app = Path(work) / "specialized"
    example_program = Path(example).with_name("specialized_errors.lang").read_text()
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
    lib = Path(work) / "lib.lang"
    source = Path(work) / "program.lang"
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
    source = Path(work) / "bundle.lang"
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
    source = Path(work) / "choice.lang"
    source.write_text(choice+"val value: Result[Int, Text] = choose(true)\nignore value\n")
    failed = subprocess.run([cli, "check", source], text=True, capture_output=True, timeout=15)
    assert failed.returncode == 1 and "found Result[Int, Int | Text]" in failed.stderr, failed
    assert "<errors>" not in failed.stderr, failed
