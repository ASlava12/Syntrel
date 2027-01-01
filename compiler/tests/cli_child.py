"""Child streams share the process budget, lifetime checks and behavior across backends."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
here = Path(__file__).resolve().parent
fixture = here / "fixtures/child_stream.lsyn"
lesson = here.parents[1] / "docs/tutorial/examples/child_stream.lsyn"


def run(*args, expected=b"", error=None):
    p = subprocess.run([str(x) for x in args], capture_output=True, timeout=30)
    assert p.stdout == expected, (args, p.stdout[:300], p.stderr[:300])
    if error:
        assert p.returncode and error in p.stderr, (args, p.returncode, p.stderr)
    else:
        assert p.returncode == 0 and not p.stderr, (args, p.returncode, p.stderr)


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "app"
    source = Path(work) / "probe.lsyn"
    for mode in ("start", "start-jit"):
        run(cli, mode, fixture)
        run(cli, mode, "--process-attempts", 1, fixture, error=b"E_LIMIT")
        run(cli, mode, "--process-attempts", 1, lesson, expected=b"hello\n")
    for opt in ("-O0", "-O2"):
        run(cli, "build", opt, fixture, app)
        run(app)
    run(cli, "build", "--process-attempts", 1, fixture, app)
    run(app, error=b"E_LIMIT")
    run(cli, "build", "-O2", lesson, app)
    run(app, expected=b"hello\n")

    for reason, line in [
        (b"E_RESOURCE", 'val leaked = child.start("/bin/cat")?'),
        (b"E_VISIBILITY", 'val forged = child.Stream(1)'),
        (b"E_VISIBILITY", 'ignore child.pull(1, None)'),
        (b"E_NAME", 'ignore child_exchange(1)'),
        (b"E_MOVE", 'with val stream = child.start("/bin/cat")?:\n        child.Stream.close(take stream)'),
    ]:
        source.write_text("from std import child\n@entry\nfunction main() -> Result[ExitStatus, ProcessError]:\n    "
                          + line + "\n    return Ok(ExitStatus(0))\n")
        run(cli, "check", source, error=reason)

    # A user-defined resource with no provider uses the same scoped binding.
    source.write_text('''@resource
struct Session:
    label: Text

extend Session:
    function close(take self: Self):
        ignore stdout.write_line(self.label)

function check_scope():
    with val outer = Session("outer"):
        defer:
            ignore stdout.write_line("defer")
        with val inner = Session("inner"):
            ignore stdout.write_line(outer.label + inner.label)
            return

check_scope()
''')
    for mode in ("start", "start-jit"):
        run(cli, mode, source, expected=b"outerinner\ninner\ndefer\nouter\n")

    # An assertion bypasses normal defer code. The invocation still owns the child.
    source.write_text('''from std import child
@entry
function main() -> Result[ExitStatus, ProcessError]:
    with val stream = child.start("/bin/sh", ["-c", "echo $$; exec /bin/sleep 6"])?:
        match stream.next()?:
            case child.Event.Data(block):
                ignore stdout.write_bytes(block)
                assert block.is_empty()
            case _:
                assert false
    return Ok(ExitStatus(0))
''')
    run(cli, "build", "-O2", source, app)
    for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
        p = subprocess.run(command, capture_output=True, timeout=10)
        assert p.returncode and b"E_ASSERT" in p.stderr, (command, p.stderr)
        pid = int(p.stdout)
        assert pid > 0
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            pass
        else:
            raise AssertionError(f"child {pid} survived {command}")

    # The per-value limit bounds individual chunks even for an endless producer.
    source.write_text('''from std import child
@entry
function main() -> Result[ExitStatus, ProcessError]:
    with val stream = child.start("/usr/bin/yes", timeout_ms = Some(5000))?:
        match stream.next()?:
            case child.Event.Data(block):
                assert block.byte_length() <= 64
                assert not block.is_empty()
            case _:
                assert false
    return Ok(ExitStatus(0))
''')
    for mode in ("start", "start-jit"):
        run(cli, mode, "--blob-bytes", 64, source)
    run(cli, "build", "-O2", "--blob-bytes", 64, source, app)
    run(app)

    # Follow the call through a helper and the std.child wrappers. Native
    # cancellation support does not grant launch permission to Syntrel tasks.
    for operation in ('process.capture("/bin/cat")', 'process.pipeline([["/bin/cat"]])',
                      'child.start("/bin/cat")'):
        body = (f"with val stream = {operation}?:\n        return Ok(true)"
                if operation.startswith("child.") else f"ignore {operation}\n    return Ok(true)")
        source.write_text(f'''from std import child

function launch() -> Result[Bool, ProcessError]:
    {body}

val (done, other) = with val group = tasks.scope():
    val job = group.spawn(() => launch())
    val second = group.spawn(() => launch())
    (group.join(job), group.join(second))
ignore done
ignore other
''')
        run(cli, "check", source, error=b"cannot write, print or launch processes")
