"""Large explicit schemas and deeply nested wire arguments need no options."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, expected=None, stack=False, error=None, stdin=""):
    cmd = [cli, *args]
    if stack:
        cmd = ["/bin/sh", "-c", 'ulimit -S -s 512 && exec "$@"', "test", *cmd]
    p = subprocess.run(cmd, input=stdin, text=True, capture_output=True, timeout=60)
    assert p.returncode == int(error is not None), (args[:3], p.returncode, p.stderr[:500])
    assert (error in p.stderr if error else not p.stderr), (args[:3], p.stderr[:500])
    if expected is not None:
        assert p.stdout == expected, (args[:3], len(p.stdout), p.stdout[:120])


def identity(ty):
    return f"function echo(x: {ty}) -> {ty}:\n    return x\n"


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "deep.lang"
    binary = Path(work) / "deep"
    for start, end in [("List[", "]"), ("(", ", Int)"), ("(Int) -> ", " effects []")]:
        src.write_text(identity(start * 300 + "Int" + end * 300))
        run("check", src, stack=True)

    # Deep type syntax is independent of expression recursion. A large
    # temporary parser stack must still yield a tree safe for its caller.
    for start, end in [("List[", "]"), ("Array[", ", 1]"), ("(", ",)")]:
        src.write_text(identity(start * 1200 + "Int" + end * 1200))
        run("check", src)
    src.write_text(identity("List[" * 10000 + "Int" + "]" * 10000))
    run("check", src, stack=True, error="error[E_LIMIT]")
    src.write_text(identity("List[" * 300 + "Missing" + "]" * 300))
    run("check", src, stack=True, error="error[E_NAME]")
    src.write_text(identity("List[" * 300 + "Int" + "]" * 299))
    run("check", src, stack=True, error="error[E_SYNTAX]")
    src.write_text("type Id[T] = T\ntype Row[T] = List[T]\n" +
                   identity("Id[Row[" * 500 + "UInt[8]" + "]]" * 500))
    run("check", src)
    src.write_text("""type Pair[T] = (T, T)
type Flip[A, B] = (B, A, B)
type First[A, B] = A
type Last[A, B] = B
struct Box[T]:
    value: T

function check_pair(p: Pair[Box[Int]]) -> Int:
    val (left,right) = p
    return left.value + right.value

function example() -> Int:
    val triple: Flip[Text, List[Int]] = ([20], "hi", [22])
    val (a, _, b) = triple
    val left: First[Box[Int], Text] = Box(a[0])
    val right: Last[Text, Box[Int]] = Box(b[0])
    return check_pair((left,right))
""")
    for mode in ("run", "jit"):
        run(mode, src, "example", expected="42\n")

    ty = "(" + ", ".join(["UInt[8]"] * 5000) + ")"
    arg = "(" + ", ".join(["42"] * 5000) + ")"
    src.write_text(identity(ty))
    run("run", src, "echo", arg, expected=arg + "\n")
    src.write_text("struct Wide:\n" + "".join(f"    x{i}: UInt[8]\n" for i in range(5000))
                   + "type Pair[T] = (T, T)\n" + identity("Pair[Wide]"))
    run("check", src)
    src.write_text("type Pair[T] = (T, T)\n" + identity("Pair[" * 30 + "Int" + "]" * 30))
    run("check", src, error="error[E_LIMIT]")

    # The potential depth of an element does not charge an empty list.
    src.write_text(identity("List[" + "(" * 135 + "UInt[8]" + ",)" * 135 + "]"))
    for mode in ("run", "jit"):
        run(mode, src, "echo", "[]", expected="[]\n")

    depth = 300
    ty = "List[" * depth + "UInt[8]" + "]" * depth
    arg = "[" * depth + "42" + "]" * depth
    src.write_text(identity(ty))
    for mode in ("run", "jit"):
        run(mode, src, "echo", arg, expected=arg + "\n", stack=True)
    src.write_text(identity(ty) + f"""
@entry
function main():
    val x: {ty} = []
    assert echo(x).length() == 0
""")
    run("build", src, binary)
    subprocess.run([binary], check=True, timeout=30)

    # Each new closure retains its predecessor. Reading the last index
    # requires only one call even when the ownership chain is very long.
    source = """type Thunk = () -> Int effects []

function base() -> Int:
    effects []
    return 42

function pick(previous: Thunk, index: Int) -> Int:
    effects []
    if index < 0:
        return previous()
    return index

function chain(n: Int) -> Thunk:
    effects []
    var cb: Thunk = base
    for i in range(0, n):
        val previous = cb
        cb = () => pick(previous, i)
    return cb

"""
    session = source + """var kept = chain(12000)
val copy = kept
kept = base
kept()
copy()
:quit
"""
    for flags in ([], ["--jit"]):
        run("repl", *flags, stdin=session, stack=True, expected="42\n11999\n")

    src.write_text(source + """function sample(n: Int) -> Int:
    val f = chain(n)
    return f()

@entry
function main():
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => sample(6000))
        val second = group.spawn(() => sample(6001))
        (group.join(first), group.join(second))
    assert a + b == 11999
""")
    for mode in ("run", "jit"):
        run(mode, src, "sample", "20000", stack=True, expected="19999\n")
        run(mode, "--list-live-bytes", "8192", src, "sample", "20000",
            stack=True, error="error[E_LIMIT]")
    for mode in ("start", "start-jit"):
        run(mode, src, stack=True, expected="")
    run("build", src, binary)
    subprocess.run(["/bin/sh", "-c", 'ulimit -S -s 512 && exec "$@"', "test", binary],
                   check=True, timeout=30)
