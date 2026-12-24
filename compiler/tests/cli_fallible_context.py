"""Error ordering and ownership at fallible cleanup boundaries."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, example = sys.argv[1:]
base = Path(example).read_text().split("function write_report")[0]


def run(command, output="", code=None, data=""):
    p = subprocess.run(command, input=data, text=True, capture_output=True, timeout=25)
    if code:
        assert p.returncode == 1 and f"error[{code}]" in p.stderr and not p.stdout, (command, p)
    else:
        assert (p.returncode, p.stdout, p.stderr) == (0, output, ""), (command, p)
    return p.stderr


def modes(path, output, data=""):
    app = root / "app"
    run([cli, "build", path, app])
    for command in ([cli, "start", path], [cli, "start-jit", path], [app]):
        run(command, output, data=data)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    source = root / "checks.lang"
    modes(example, "write report\nclose report\nclose log\n")
    source.write_text('''@resource
struct Output:
    name: Text
    fail: Bool

impl FallibleContext[Text, Text] for Output:
    function provide(borrow self: Self) -> Text:
        return self.name

    function close(take self: Self) -> Result[Unit, Text]:
        ignore stdout.write_line(self.name)
        if self.fail:
            return Err(self.name)
        return Ok(())

function process_data(body: Bool, inner: Bool, outer: Bool) -> Result[Int, List[Text]]:
    with Output("outer", outer):
        with Output("inner", inner):
            if body:
                return Err(["body"])
            return Ok(10)

match process_data(true, true, true):
    case Err(errors):
        assert errors == ["body", "inner", "outer"]
    case Ok(_):
        assert false

function fail() -> Result[Int, List[Text]]:
    return Err(["io"])

function step(n: Int) -> Result[Int, List[Text]]:
    with Output("parent", true):
        while true:
            with Output("leaf", true):
                defer:
                    ignore stdout.write_line("defer")
                if n == 1:
                    break
                if n == 2:
                    continue
                if n == 3:
                    val x = fail()?
                    return Ok(x)
            return Ok(0)
    return Ok(1)

function verify(n: Int):
    match step(n):
        case Err(errors):
            if n == 3:
                assert errors == ["io", "leaf", "parent"]
            else:
                assert errors == ["leaf", "parent"]
        case Ok(_):
            assert false

verify(0)
verify(1)
verify(2)
verify(3)

function tail() -> Result[Int, List[Text]]:
    val outcome: Result[Int, List[Text]] = with val name = Output("tail", true):
        Err(["body"])
    return outcome
match tail():
    case Err(errors):
        assert errors == ["body", "tail"]
    case Ok(_):
        assert false

function block_value() -> Result[Int, List[Text]]:
    val n = with Output("value", true):
        1
    return Ok(n)
match block_value():
    case Err(errors):
        assert errors == ["value"]
    case Ok(_):
        assert false

val nested = do -> Result[Int, List[Text]]:
    with Output("local", true):
        return Ok(2)
    Ok(1)
match nested:
    case Err(errors):
        assert errors == ["local"]
    case Ok(_):
        assert false

function verify_both(body: Bool, inner: Bool, outer: Bool, expected: List[Text]):
    match process_data(body, inner, outer):
        case Err(errors):
            assert errors == expected
        case Ok(n):
            assert n == 10
            assert expected.length() == 0

verify_both(false, false, false, [])
verify_both(false, false, true, ["outer"])
verify_both(false, true, false, ["inner"])
verify_both(false, true, true, ["inner", "outer"])
verify_both(true, false, false, ["body"])
verify_both(true, false, true, ["body", "outer"])
verify_both(true, true, false, ["body", "inner"])

function protected() -> Result[Unit, List[Text]]:
    val first = Output("safe", false)
    defer:
        ignore Output.close(take first)
    with Output("failed", true):
        pass
    assert false
    return Ok(())

match protected():
    case Err(errors):
        assert errors == ["failed"]
    case Ok(_):
        assert false
''')
    modes(source, "inner\nouter\n" + "defer\nleaf\nparent\n" * 4 +
          "tail\nvalue\nlocal\n" + "inner\nouter\n" * 7 + "failed\nsafe\n")

    # A failed close cancels the prepared handoff. The next reader must
    # continue at the correct byte in both branches.
    source.write_text(base + '''function acquire(fail: Bool) -> Result[Reader[Bytes], List[Text]]:
    with val src = stdin.chunks(1):
        ignore src.next()
        with Output("release", fail):
            return Ok(take src)

match acquire(true):
    case Ok(_):
        assert false
    case Err(errors):
        assert errors == ["close release"]
match acquire(false):
    case Ok(rest):
        match rest.next():
            case Some(Ok(chunk)):
                assert chunk == b"c"
            case _:
                assert false
    case Err(_):
        assert false
''')
    modes(source, "", "abc")

    source.write_text('''enum Fault:
    Write
    Close(name: Text)

@resource
struct Sink:
    label: Text

impl FallibleContext[Text, Fault] for Sink:
    function provide(borrow self: Self) -> Text:
        return self.label
    function close(take self: Self) -> Result[Unit, Fault]:
        return Err(Fault.Close(self.label))

function write() -> Result[Unit, Fault]:
    return Err(Fault.Write)

function run() -> Result[Unit, List[Fault]]:
    with Sink("file"):
        write().map_error(error => [error])?
    return Ok(())

match run():
    case Err(errors):
        assert errors == [Fault.Write, Fault.Close("file")]
    case Ok(_):
        assert false
''')
    modes(source, "")

    for code, bad in [
        ("E_RESOURCE", '''function bad() -> Result[Unit, List[Text]]:
    val lost = Output("owner", false)
    with Output("failed", true):
        pass
    ignore Output.close(take lost)
    return Ok(())'''),
        ("E_RESOURCE", '''function bad() -> Result[Output, List[Text]]:
    with Output("close", true):
        return Ok(Output("leak", false))'''),
        ("E_INTERFACE", '''function bad() -> Result[Unit, Text]:
    with Output("close", true):
        return Ok(())'''),
        ("E_INTERFACE", '''function bad():
    with Output("close", true):
        pass'''),
        ("E_CONTROL", '''function bad() -> Result[Unit, List[Text]]:
    defer:
        with Output("close", true):
            pass
    return Ok(())'''),
        ("E_PROPAGATE", '''function bad() -> Result[Unit, List[Text]]:
    val x: Result[Unit, Text] = with Output("close", true):
        Ok(())
    ignore x
    return Ok(())'''),
        ("E_MUST_USE", '''function bad() -> Result[Unit, List[Text]]:
    val pending: Result[Unit, List[Text]] = with Output("close", true):
        Ok(())
    return Ok(())'''),
    ]:
        source.write_text(base + bad + "\n")
        try:
            run([cli, "check", source], code=code)
        except AssertionError:
            print(bad)
            raise

    heterogeneous = Path(example).with_name("heterogeneous_errors.lang")
    modes(heterogeneous, "write report\nflush report\nclose audit\n")
    definitions = heterogeneous.read_text().split("function report")[0]
    source.write_text(definitions + '''
enum Errors[T]:
    Operation(error: T)
    Cleanup(error: FlushError)

function attempt(ok: Bool) -> Result[Int, WriteError]:
    if ok:
        return Ok(42)
    return Err(WriteError("failed"))

function batch(ok: Bool) -> Result[Int, List[Errors[WriteError]]]:
    val n: Int = ok |> (value => attempt(value))?
    val m = ok |> (value => attempt(value))?
    assert n == m
    return Ok(n)

function nested(ok: Bool) -> Result[Int, List[Errors[WriteError]]]:
    val n: Int = ok |> (value => Ok(attempt(value)?))?
    return Ok(n)

function forward() -> Result[Unit, List[Errors[WriteError]]]:
    with Writer("output"):
        val n = batch(false)?
        assert n == 42
    return Ok(())

function simple() -> Result[Unit, List[WriteError]]:
    write("x")?
    return Ok(())

enum Choice:
    Primary(error: WriteError)
    Secondary(error: WriteError)

function selected() -> Result[Unit, List[Choice]]:
    write("x").map_error(error => Choice.Secondary(error))?
    return Ok(())

match selected():
    case Err(errors):
        assert errors == [Choice.Secondary(WriteError("write x"))]
    case Ok(_):
        assert false

val cleanup = do -> Result[Unit, List[Failure]]:
    with AuditLog("events"):
        with Writer("output"):
            return Ok(())
    Ok(())
match cleanup:
    case Err(errors):
        assert errors == [Failure.Flush(FlushError("output")), Failure.Audit(AuditError("events"))]
    case Ok(_):
        assert false

match nested(false):
    case Err(errors):
        assert errors == [Errors.Operation(WriteError("failed"))]
    case Ok(_):
        assert false
match batch(true):
    case Ok(n):
        assert n == 42
    case Err(_):
        assert false
match simple():
    case Err(errors):
        assert errors == [WriteError("write x")]
    case Ok(_):
        assert false
match forward():
    case Err(errors):
        assert errors == [Errors.Operation(WriteError("failed")), Errors.Cleanup(FlushError("output"))]
    case Ok(_):
        assert false

val local = do -> Result[Unit, List[Failure]]:
    with Writer("local"):
        write("local")?
    Ok(())
match local:
    case Err(errors):
        assert errors == [Failure.Write(WriteError("write local")), Failure.Flush(FlushError("local"))]
    case Ok(_):
        assert false
''')
    modes(source, "")

    for code, target, action in [
        ("E_PROPAGATE", "List[Pair[WriteError, WriteError]]", 'write("x")?'),
        ("E_INTERFACE", "List[Pair[FlushError, FlushError]]", 'with Writer("x"):\n        pass'),
        ("E_PROPAGATE", "List[FlushError]", 'write("x")?'),
        ("E_INTERFACE", "List[WriteError]", 'with Writer("x"):\n        pass'),
        ("E_PROPAGATE", "List[Option[WriteError]]", 'write("x")?'),
        ("E_PROPAGATE", "List[Extra]", 'write("x")?'),
        ("E_PROPAGATE", "Extra", 'write("x")?'),
    ]:
        source.write_text(definitions + f'''
enum Pair[T, U]:
    First(error: T)
    Second(error: U)

enum Extra:
    Detail(error: WriteError, index: Int)

function invalid() -> Result[Unit, {target}]:
    {action}
    return Ok(())
''')
        diagnostic = run([cli, "check", source], code=code)
        if "Pair[" in target:
            assert "both First and Second match" in diagnostic, diagnostic

    # Function bodies stay byte-for-byte identical. Reuse must account
    # for propagated, cleanup and task tags after an enum edit.
    def check_reordered(original, variants, expected):
        reordered = original.replace(variants, "\n".join(reversed(variants.splitlines())))
        assert reordered != original
        source.write_text(original)
        output = root / "incremental"
        process = subprocess.Popen([cli, "build", "--session", source, output],
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True)
        try:
            for edit in (None, reordered, original):
                if edit is not None:
                    source.write_text(edit)
                    process.stdin.write("\n")
                    process.stdin.flush()
                for line in process.stdout:
                    assert not line.startswith("error["), line
                    if line.startswith("AOT object "):
                        break
                else:
                    raise AssertionError("build stopped before publishing the program")
                run([output], expected)
            process.communicate(":quit\n", timeout=10)
            assert process.returncode == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()

    check_reordered(heterogeneous.read_text(),
                    "    Write(error: WriteError)\n    Flush(error: FlushError)\n    Audit(error: AuditError)",
                    "write report\nflush report\nclose audit\n")
    check_reordered(heterogeneous.with_name("task_errors.lang").read_text(),
                    "    Network(error: Offline)\n    Input(error: Missing)\n    Data(error: Invalid)", "")

    # Keep a real file error (including its byte offset) ahead of the
    # cleanup failure. Core enums are valid payloads of a user error type.
    document = root / "input.txt"
    source.write_text(definitions + '''
enum DisplayFailure:
    Read(cause: FileError)
    Print(cause: ConsoleError)
    Close(cause: AuditError)

function display(path: Text) -> Result[Unit, List[DisplayFailure]]:
    with AuditLog("events"):
        val content = files.read_text(path)?
        stdout.write_line(content)?
    return Ok(())

@entry
function main(args: List[Text]) -> ExitStatus:
    match display(args[0]):
        case Err(errors):
            for error in errors:
                match error:
                    case DisplayFailure.Read(FileError.InvalidUtf8(offset)):
                        ignore stdout.write_line(f"invalid at {offset}")
                    case DisplayFailure.Read(FileError.NotFound):
                        ignore stdout.write_line("missing")
                    case DisplayFailure.Close(cause):
                        ignore stdout.write_line(cause.log)
                    case _:
                        assert false
        case Ok(_):
            assert false
    return ExitStatus(0)
''')
    app = root / "display"
    run([cli, "build", source, app])
    for content, expected in [(None, "missing"), (b"abc\xff", "invalid at 3"), (b"test", "test")]:
        if content is not None:
            document.write_bytes(content)
        for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
            run([*command, document], expected + "\nevents\n")
