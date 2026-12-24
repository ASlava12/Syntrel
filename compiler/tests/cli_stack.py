"""Automatic call depth for programs, function calls, sessions and worker threads."""
from pathlib import Path
import resource
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
direct = """function depth(n: Int[32]) -> Int[32]:
    if n == 0:
        return 0
    return depth(n - 1) + 1
"""
indirect = """function apply(next: (Int[32]) -> Int[32] effects [], n: Int[32]) -> Int[32]:
    return next(n)

""" + direct.replace("return depth(", "return apply(depth, ")
large = direct.replace("    return depth(n - 1) + 1", """    var buffer = array.fill(n, 256)
    buffer[n % 256] = 1
    val next = depth(n - 1)
    return next + buffer[n % 256]""")
entry = """
@entry
function main() -> ExitStatus:
    assert depth(5000) == 5000
    return ExitStatus(0)
"""
tasks = """
@entry
function main() -> ExitStatus:
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => depth(1200))
        val second = group.spawn(() => depth(1201))
        (group.join(first), group.join(second))
    assert a + b == 2401
    return ExitStatus(0)
"""


def run(*cmd, stdin="", output="", error=None):
    p = subprocess.run(cmd, input=stdin, text=True, capture_output=True, timeout=40)
    assert p.returncode == int(error is not None), (cmd, p)
    if error is not None:
        assert "error[E_LIMIT]" in p.stderr and error in p.stderr, p
    if output is not None:
        assert p.stdout == output, p
    return p


stack_error = "insufficient native stack space"
with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "depth.lang"
    app = Path(work) / "app"
    for body in (direct, indirect):
        src.write_text(body + entry)
        for mode in ("run", "jit"):
            run(cli, mode, src, "depth", "5000", output="5000\n")
        for mode in ("start", "start-jit"):
            run(cli, mode, src)
            run(cli, mode, "--steps", "64", src, error="step budget exhausted")
        run(cli, "jit", src, "depth", "10000000", error=stack_error)
        for level in ("-O0", "-O2"):
            run(cli, "build", level, src, app)
            run(app)
        src.write_text(body + entry.replace("5000", "10000000"))
        run(cli, "start-jit", src, error=stack_error)
        for level in ("-O0", "-O2"):
            run(cli, "build", level, "--trace", src, app)
            result = run(app, error=stack_error)
            assert "called from:" in result.stderr and "older calls omitted" in result.stderr, result
        run(cli, "build", "--session", src, app, stdin=":quit\n", output=None)
        run(app, error=stack_error)

    src.write_text(large + entry.replace("5000", "10000000"))
    run(cli, "build", "-O0", src, app)
    run(app, error=stack_error)
    bundle = Path(work) / "bundle"
    run(cli, "build-bundle", bundle, f"deep={src}")
    run(bundle / "run", "deep", error=stack_error)

    # Same binary and depth, different stack space. The O0 array must
    # survive the recursive call. Change the soft limit only in the child.
    soft, hard = resource.getrlimit(resource.RLIMIT_STACK)
    if soft == resource.RLIM_INFINITY or soft >= 4 * 1024**2:
        src.write_text(large + entry.replace("5000", "500"))
        run(cli, "build", "-O0", src, app)
        run(app)
        small = subprocess.run(["/bin/sh", "-c", 'ulimit -S -s 512 && exec "$1"', "test", app],
                               text=True, capture_output=True, timeout=30)
        assert small.returncode == 1 and stack_error in small.stderr, small

    # A worker may have a much smaller stack than its parent. The saved
    # lower bound must refer to the worker's own address range.
    for deep in (False, True):
        src.write_text(direct + (tasks.replace("1200", "10000000") if deep else tasks))
        error = stack_error if deep else None
        if not deep:
            run(cli, "start", src)
        run(cli, "start-jit", src, error=error)
        run(cli, "build", "--session", src, app, stdin=":quit\n", output=None)
        run(app, error=error)
    for flags in ([], ["--jit"]):
        run(cli, "repl", *flags, stdin=direct + "\ndepth(5000)\n:quit\n", output="5000\n")
    src.write_text(direct + "\n@test\nfunction deep():\n    assert depth(5000) == 5000\n")
    for flag in ("--both", "--aot"):
        assert "1 passed" in run(cli, "test", flag, src, output=None).stdout
