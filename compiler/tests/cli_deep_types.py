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
    return p.stderr


def identity(ty):
    return f"function echo(x: {ty}) -> {ty}:\n    return x\n"


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "deep.lsyn"
    binary = Path(work) / "deep"
    # Resolve children first so the shape cache cannot hide the old depth cap.
    chain = "".join(f"interface I{i:03} extends I{i+1:03}:\n    function read(self: Self) -> Int\n"
                    for i in range(100))
    src.write_text(chain + "interface I100:\n    function read(self: Self) -> Int\n")
    run("check", src, stack=True)
    src.write_text(chain + "interface I100 extends I000:\n    function read(self: Self) -> Int\n")
    run("check", src, stack=True, error="error[E_INTERFACE]")

    # A shared generic ancestor reaches each leaf through 72 parents.
    # Charging once per path used to exhaust the million-node budget.
    width = 72
    base = "interface Base[T]:\n" + "".join(
        f"    function m{i}(self: Self, x: T) -> T\n" for i in range(width))
    middle = "".join(f"interface Middle{i}[T] extends Base[T]:\n    function extra(self: Self) -> T\n"
                     for i in range(width))
    for arg in ("T", "Int"):
        parents = ", ".join(f"Middle{i}[{arg}]" for i in range(width))
        leaves = "".join(f"interface Leaf{i}[T] extends {parents}:\n    function leaf(self: Self) -> T\n"
                         for i in range(width))
        src.write_text(base + middle + leaves)
        run("check", src, stack=True)

    # Same shared schema, different arguments or effect bounds. Neither
    # parent order nor a stricter sibling may change the original promise.
    diamond = """interface Reader[T]:
    function read(self: Self) -> T:
        effects [identity]
interface Left[T] extends Reader[T]:
    function read(self: Self) -> T:
        effects []
interface Right[T] extends Reader[T]:
    function read(self: Self) -> T
interface Both extends PARENTS:
    function read(self: Self) -> Int
"""
    broad = """impl Right[Int] for Int:
    function read(self: Self) -> Int:
        effects [identity]
        return Shared(self).get()
"""
    for parents in ("Left[Int], Right[Int]", "Right[Int], Left[Int]"):
        program = diamond.replace("PARENTS", parents)
        src.write_text(program + broad)
        run("check", src)
        src.write_text(program + broad.replace("Right[Int]", "Both"))
        run("check", src, error="broader effect bound")
        conflict = diamond.replace("PARENTS", parents.replace("Left[Int]", "Left[Bool]"))
        src.write_text(conflict.replace("read(self: Self) -> Int", "other(self: Self) -> Int"))
        diagnostic = run("check", src, error="conflicting inherited contracts")
        line = next(i for i, text in enumerate(conflict.splitlines(), 1) if text.startswith("interface Both "))
        header = conflict.splitlines()[line - 1]
        for name in ("Left", "Right"):
            assert f"deep.lsyn:{line}:{header.index(name) + 1}" in diagnostic, diagnostic
        assert "deep.lsyn:2:5" in diagnostic, diagnostic

    # Reordering parameters on one path must preserve postconditions.
    swapped = """interface Read[T]:
    function read(self: Self, fallback: T) -> T:
        ensures result == fallback
        effects []
interface Left[A, B] extends Read[B]:
    function read(self: Self, fallback: B) -> B:
        ensures result == fallback
interface Right[A, B] extends Read[A]:
    function read(self: Self, fallback: A) -> A:
        ensures result == fallback
interface Both[A, B] extends Left[B, A], Right[A, B]:
    function read(self: Self, fallback: A) -> A:
        ensures result == fallback
impl Both[Int, Bool] for Int:
    function read(self: Self, fallback: Int) -> Int:
        ensures result == fallback
        return fallback
function use[X: Both[Int, Bool]](x: X) -> Int:
    effects []
    return x.read(42)
@test
function check_swap():
    assert use(0) == 42
"""
    src.write_text(swapped)
    for mode in ("--both", "--aot"):
        run("test", mode, src)
    src.write_text(swapped.replace("Left[B, A]", "Left[A, B]"))
    run("check", src, error="conflicting inherited contracts")

    # A phantom type argument keeps the layout small while each Box
    # requires a separate structural proof for its own argument.
    proof = """interface Reader:
    function read(self: Self) -> Int
struct Leaf:
    value: Int
extend Leaf:
    function read(self: Self) -> Int:
        return self.value
struct Box[T]:
    value: Int
extend[T: Reader] Box[T]:
    function read(self: Self) -> Int:
        return 1
function use_reader[T: Reader](x: T) -> Int:
    return x.read()
function probe(x: {owner}) -> Int:
    return use_reader(x)
"""
    for leaf, error in [("Leaf", None), ("Int", "error[E_INTERFACE]")]:
        src.write_text(proof.format(owner="Box[" * 70 + leaf + "]" * 70))
        run("check", src, stack=True, error=error)

    # Both methods require T: Reader. Expanding the same dependency twice
    # per level used to exhaust the work quota at just 15 wrappers.
    shared = proof.replace("interface Reader:", """interface Reader:
    function size(self: Self) -> Int""").replace("Box[T]:\n    function read", """Box[T]:
    function size(self: Self) -> Int:
        return 1
    function read""").replace("extend Leaf:", """extend Leaf:
    function size(self: Self) -> Int:
        return 42""")
    owner = "Box[" * 30 + "Leaf" + "]" * 30
    src.write_text(shared.format(owner=owner))
    run("check", src, stack=True)
    # Independent calls should not spend a shared default check quota.
    src.write_text(shared.format(owner=owner).replace("    return use_reader(x)",
                   "    ignore use_reader(x)\n" * 120 + "    return use_reader(x)"))
    run("check", src, stack=True)
    src.write_text(shared.format(owner=owner).replace("extend Leaf:\n    function size",
                                                       "extend Leaf:\n    function other"))
    run("check", src, stack=True, error="missing or incompatible method 'size'")
    # Same concrete type, different interface. Both bounds are required.
    extra = """interface Sized:
    function size(self: Self) -> Int
"""
    src.write_text(extra + proof.replace("extend[T: Reader]", "extend[T: Reader & Sized]").format(owner="Box[Leaf]"))
    run("check", src, stack=True, error="missing or incompatible method 'size'")

    # Same interface, different concrete arguments. The second lacks read.
    pair = proof.replace("struct Box[T]", "struct Box[A, B]").replace(
        "extend[T: Reader] Box[T]", "extend[A: Reader, B: Reader] Box[A, B]")
    src.write_text(pair.format(owner="Box[Leaf, Int]"))
    run("check", src, stack=True, error="missing or incompatible method 'read'")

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

    # Keeping transitive dependency sets here would cost quadratic space.
    aliases = "".join(f"type Item{i} = Item{i+1}\n" for i in range(10000))
    src.write_text(aliases + "type Item10000 = Int\n" + identity("Item0"))
    run("check", src, stack=True)

    # The chain shares one wide concrete shape even for forward references.
    wide = "struct Wide:\n" + "".join(f"    x{i}: Int\n" for i in range(500))
    src.write_text(aliases + "type Item10000 = Wide\n" + wide +
                   "function inspect(borrow x: Item0) -> Int:\n    return x.x499\n")
    run("check", src, stack=True)
    for declaration, error in [
        ("struct Hidden:\n    x: Int\npublic type Alias = Hidden\n", "error[E_VISIBILITY]"),
        ("struct Box[T]:\n    value: T\ntype Alias = Box\n", "expects 1 generic"),
        ("distinct type Meter = Int\ntype Alias = Meter\nfunction f(m: Alias) -> Int:\n    return m\n",
         "expected Int, found Meter"),
        ("type Alias = Later\ntype Later = Alias\n", "recursive by-value"),
    ]:
        src.write_text(declaration)
        run("check", src, error=error)

    # Distinct declarations contribute their full source width, including
    # when the entire table is referenced by a single parameter.
    width = 144
    fields = "".join(f"    x{i}: UInt[8]\n" for i in range(width))
    rows = "".join(f"struct Row{i}:\n" + fields for i in range(width))
    table = "struct Table:\n" + "".join(f"    r{i}: Row{i}\n" for i in range(width))
    src.write_text(rows + table + "function inspect(borrow x: Table) -> UInt[8]:\n    return x.r0.x0\n")
    run("check", src, stack=True)
    # A shared declaration reached through two aliases still counts once.
    diamond = "struct Root0:\n" + fields
    for i in range(12):
        diamond += (f"type Left{i} = Root{i}\ntype Right{i} = Root{i}\n"
                    f"struct Root{i+1}:\n    a: Left{i}\n    b: Right{i}\n")
    src.write_text(diamond)
    run("check", src, error="excessive by-value type expansion")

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
