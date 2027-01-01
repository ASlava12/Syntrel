"""Finite call graphs and disjoint arguments should not hit count ceilings."""
import itertools
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, error=None):
    result = subprocess.run(args, text=True, capture_output=True, timeout=90)
    assert result.returncode == int(error is not None), (args, result.stderr[:800])
    if error:
        assert f"error[{error}]" in result.stderr, result.stderr[:800]
    else:
        assert not result.stderr, result.stderr[:800]
    return result


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "wide.lsyn"
    app = Path(work) / "program"

    # Exercise both the per-body demand map and the whole-program worklist.
    for batch in (100, 4100):
        lines = ["function value[T]() -> Int:", "    return 7"]
        for i in range(4100):
            if i % batch == 0:
                lines.append(f"function batch_{i}():")
            lines.append(f"    ignore value::[Array[Bool, {i+1}]]()")
        lines.append("    assert value::[Array[Bool, 4100]]() == 7")
        src.write_text("\n".join(lines) + "\n")
        count = 4100 + 4100 // batch
        assert f"OK: {count} functions" in run(cli, "check", src).stdout
    session = subprocess.run([cli, "check", "--session", src], input="\n:quit\n",
                             text=True, capture_output=True, timeout=30, check=True)
    assert session.stdout.count("OK: 4101 functions") == 2, session.stderr[:800]
    src.write_text(src.read_text() + "batch_0()\n")
    run(cli, "start", src)
    run(cli, "start-jit", src)
    run(cli, "build", src, app)
    run(app)

    # Wide phantom arguments must not impose a name-length limit. Keep
    # the symbolic and concrete paths consistent through cache replay.
    wide = "(" + "Int, " * 16383 + "Int)"
    definitions = f"type Wide = {wide}\ntype LastBool = {wide[:-4]}Bool)\n"
    body = """function value[T](n: Int) -> Int:
    val inc: (Int) -> Int effects [] = x => x + 1
    if n == 0:
        return inc(6)
    return value::[T](n - 1)
function probe() -> Int:
    return value::[Wide](1) + value::[LastBool](2) + value::[Wide](3)
assert probe() == 21
"""
    src.write_text(definitions + body)
    for mode in ("run", "jit"):
        assert run(cli, mode, src, "probe").stdout == "21\n"
    wide_app = Path(work) / "wide-program"
    run(cli, "build", src, wide_app)
    run(wide_app)

    def session_check(*options):
        return subprocess.run([cli, "check", "--session", *options, src], input="\n:quit\n",
                              text=True, capture_output=True, timeout=30, check=True).stdout

    # Replaying a recursive instance should not need a second copy of
    # its own argument. One wide specialization fits the default cache.
    single = body.replace("LastBool](2)", "Wide](2)")
    src.write_text(definitions + single)
    assert "4 functions, 3 reused, 0 checked" in session_check()

    # Different callers and different templates share the same type payload.
    callers = "".join(f"function caller{i}() -> Int:\n    return value{i % 2}::[Wide]()\n" for i in range(32))
    src.write_text(definitions + """function value0[T]() -> Int:
    return 7
function value1[T]() -> Int:
    return 8
""" + callers)
    assert "34 functions, 34 reused, 0 checked" in session_check()

    # Repeated arguments in one definition must fit its source key too.
    alternating = "(" + "Int, Bool, " * 8191 + "Int, Bool)"
    src.write_text(f"type Wide = {alternating}\nfunction value[T]() -> Int:\n    return 7\n"
                   "function caller():\n" + "    ignore value::[Wide]()\n" * 32)
    assert "2 functions, 2 reused, 0 checked" in session_check()

    # Identical type spellings must respect parameter positions and Self.
    src.write_text("""function identity[T](x: T) -> T:
    return x
struct A:
    n: Int
struct B:
    flag: Bool
extend A:
    function copy(self: Self) -> Self:
        return identity::[Self](self)
extend B:
    function copy(self: Self) -> Self:
        return identity::[Self](self)
function first[T, U](x: T, y: U) -> T:
    ignore y
    return identity::[T](x)
function second[U, T](x: U, y: T) -> T:
    ignore x
    return identity::[T](y)
function probe() -> (Int, Bool):
    return (first(A(42).copy().n, false), second(0, B(true).copy().flag))
""")
    assert run(cli, "run", src, "probe").stdout == "(42, true)\n"

    # Namespace bindings for the same spelling differ across files.
    (src.parent / "base.lsyn").write_text("""public type Number = Int
public type Flag = Bool
public function identity[T](x: T) -> T:
    return x
""")
    (src.parent / "left.lsyn").write_text("""from base import Number as Item, identity
public function left() -> Item:
    return identity::[Item](42)
""")
    (src.parent / "right.lsyn").write_text("""from base import Flag as Item, identity
public function right() -> Item:
    return identity::[Item](true)
""")
    src.write_text("""from left import left
from right import right
function probe() -> (Int, Bool):
    return (left(), right())
""")
    assert run(cli, "run", src, "probe").stdout == "(42, true)\n"
    assert "5 functions, 5 reused, 0 checked" in session_check()
    (src.parent / "right.lsyn").write_text("""from base import Flag, identity
public function right() -> Flag:
    return identity::[Item](true)
""")
    assert "right.lsyn" in run(cli, "check", src, error="E_NAME").stderr

    # Invalid imports in later arguments must not hide an earlier error.
    (src.parent / "base.lsyn").write_text("type Private = Int\n")
    src.write_text("""import base as lib
function pair[A, B]() -> Int:
    return 7
function probe() -> Int:
    return pair::[Missing, lib.Private]()
""")
    assert "Missing" in run(cli, "check", src, error="E_NAME").stderr
    src.write_text(src.read_text().replace("Missing", "Int"))
    assert "Private" in run(cli, "check", src, error="E_VISIBILITY").stderr

    # Interface inference used to stop after 200,000 steps even though
    # every call has a unique result and reuses the same specialization.
    members = "".join(f"    function get{i}(self: Self) -> T\n" for i in range(100))
    methods = "".join(f"    function get{i}(self: Self) -> Int:\n        return self.x\n" for i in range(100))
    repeated = ("struct Box:\n    x: Int\ninterface Get[T]:\n" + members
                + "impl Get[Int] for Box:\n" + methods
                + "function value[S: Get[T], T](item: S) -> T:\n    return item.get0()\n"
                + "function probe():\n    val b = Box(1)\n" + "    ignore value(b)\n" * 2000)
    src.write_text(repeated)
    assert "102 functions, 102 reused, 0 checked" in session_check()
    src.write_text(repeated + "    ignore value(true)\n")
    diagnostic = run(cli, "check", src, error="E_INTERFACE").stderr
    assert "ignore value(true)" in diagnostic and "Bool" in diagnostic, diagnostic[:500]

    # Cycle through more receiver types than the recent proof cache
    # retains. Evicting a proof must not change values or dependencies.
    receivers = "".join(
        f"struct R{i}:\n    n: Int\nextend R{i}:\n    function read(self: Self) -> Int:\n"
        f"        return self.n + {i}\n" for i in range(12))
    calls = "".join(f"    val v{i} = read_value(R{i % 12}({i}))\n" for i in range(24))
    src.write_text("interface Read[T]:\n    function read(self: Self) -> T\n" + receivers
                   + "function read_value[S: Read[T], T](x: S) -> T:\n    return x.read()\n"
                   + "function probe() -> Int:\n" + calls
                   + "    return " + " + ".join(f"v{i}" for i in range(24)) + "\n")
    assert run(cli, "run", src, "probe").stdout == f"{sum(i + i % 12 for i in range(24))}\n"
    assert "25 functions, 25 reused, 0 checked" in session_check()

    # A recursive call with a different argument is still a dependency.
    src.write_text("""function switch_type[T](n: Int) -> Int:
    if n == 0:
        return 7
    if n == 1:
        return switch_type::[T](0)
    return switch_type::[Int](n - 1)
function probe() -> Int:
    return switch_type::[Bool](2)
""")
    assert "3 functions, 3 reused, 0 checked" in session_check()
    assert run(cli, "run", src, "probe").stdout == "7\n"
    src.write_text(definitions + body)

    # Room for both large typed requests, independent of symbol length.
    report = session_check("--cache-bytes", "67108864")
    assert "6 functions, 4 reused, 0 checked" in report, report[:500]
    keys = [line.split()[0] for line in report.splitlines() if "value::[#" in line]
    assert len(set(keys)) == 2 and max(map(len, keys)) < 48, report[:500]
    repeated = session_check("--cache-bytes", "67108864")
    assert keys == [line.split()[0] for line in repeated.splitlines() if "value::[#" in line]

    linked = subprocess.run([cli, "build", "--session", "--cache-bytes", "67108864", src, wide_app],
                            input="\n:quit\n", text=True, capture_output=True, timeout=60, check=True)
    assert "6 reused, 0 generated" in linked.stdout, linked.stdout[:500]
    run(wide_app)

    # The first argument already exceeds the old threshold. Later
    # arguments must still participate in the specialization identity.
    src.write_text(definitions + """function pair[A, B]() -> Int:
    return 7
function probe() -> Int:
    return pair::[Wide, Int]() + pair::[Wide, Bool]()
""")
    assert "OK: 3 functions" in run(cli, "check", src).stdout

    # This parent still fits the readable form, but its lifted lambda
    # name formerly overflowed. Both sizes fit in the default cache.
    for width in (13105, 13106):
        src.write_text("type Wide = (" + "Int, " * (width - 1) + "Int)\n" + """function value[T]() -> Int:
    val inc: (Int) -> Int effects [] = x => x + 1
    return inc(6)
function probe() -> Int:
    return value::[Wide]()
""")
        assert "3 functions, 2 reused, 0 checked" in session_check()
        assert run(cli, "run", src, "probe").stdout == "7\n"

    for expression, error, detail in (("true", "E_TYPE", "instantiation of value::[…]"),
                                      ("value::[List[T]]()", "E_LIMIT", "grows on each cycle")):
        src.write_text(definitions + f"function value[T]() -> Int:\n    return {expression}\n"
                       "function probe() -> Int:\n    return value::[Wide]()\n")
        msg = run(cli, "check", src, error=error).stderr
        assert detail in msg and len(msg) < 2000, msg[:500]

    # The declaration name itself may also need a compact prefix.
    identifier = "f" * 70000
    src.write_text(f"function {identifier}[T](x: T) -> T:\n    return x\n"
                   f"function probe() -> Int:\n    return {identifier}(7)\n")
    assert "2 functions, 2 reused, 0 checked" in session_check()
    assert run(cli, "run", src, "probe").stdout == "7\n"

    # Reordering the same types reaches a fixed point. Growing a fresh
    # list around T never does and should point to the recursive call.
    src.write_text("""function flip[A, B](a: A, b: B):
    flip(b, a)
function main():
    flip(1, true)
""")
    assert "OK: 3 functions" in run(cli, "check", src).stdout
    src.write_text("""function grow[T](x: T):
    grow([x])
function main():
    grow(1)
""")
    diagnostic = run(cli, "check", src, error="E_LIMIT").stderr
    assert "distinct specializations of grow" in diagnostic and ":2:5" in diagnostic, diagnostic[:800]

    assert "type parameter 'T' grows on each cycle" in diagnostic and ":4:5" in diagnostic, diagnostic
    assert "Int to List[Int]" in diagnostic, diagnostic
    for body in ("grow((x, x))", "grow(Array(x))", "grow::[List[T]]([x])"):
        src.write_text(f"function grow[T](x: T):\n    {body}\nfunction main():\n    grow(1)\n")
        diagnostic = run(cli, "check", src, error="E_LIMIT").stderr
        assert "type parameter 'T' grows on each cycle" in diagnostic and ":2:5" in diagnostic, diagnostic

    src.write_text("""function grow[T]():
    grow::[List[T]]()
function main():
    grow::[Int]()
""")
    diagnostic = run(cli, "check", src, error="E_LIMIT").stderr
    assert "type parameter 'T' grows on each cycle" in diagnostic, diagnostic

    src.write_text("""function grow[T](x: T):
    relay([x])
function relay[U](x: U):
    grow(x)
function main():
    grow(1)
""")
    diagnostic = run(cli, "check", src, error="E_LIMIT").stderr
    assert "type parameter 'T' grows on each cycle" in diagnostic, diagnostic
    assert all(f":{line}:5" in diagnostic for line in (2, 4, 6)), diagnostic

    # A wrapper reaches its original slot after two permutations.
    src.write_text("""function rotate[A, B](a: A, b: B):
    rotate(b = a, a = [b])
function main():
    rotate(1, true)
""")
    diagnostic = run(cli, "check", src, error="E_LIMIT").stderr
    assert "grows on each cycle" in diagnostic, diagnostic

    # A local shadow, a constant type and a growing but then discarded
    # slot all reach fixed points. Recheck through the incremental cache.
    for body, count in (("grow([1])", 3), ("grow::[List[Int]]([1])", 3),
                        ("if true:\n        val x = 1\n        grow([x])", 3)):
        src.write_text(f"function grow[T](x: T):\n    {body}\nfunction main():\n    grow(1)\n")
        assert f"OK: {count} functions" in run(cli, "check", src).stdout
    src.write_text("""function rotate[A, B](a: A, b: B):
    rotate(b = 1, a = [b])
function main():
    rotate(1, true)
""")
    finite = subprocess.run([cli, "check", "--session", src], input="\n:quit\n",
                            text=True, capture_output=True, timeout=30, check=True)
    assert finite.stdout.count("OK: 4 functions") == 2, finite

    # A local variable preserves its type even when its value is changed.
    for body in (
        "val y = [x]\n    grow(y)",
        "val y: List[T] = [x]\n    grow(y)",
        "var y = [x]\n    y = [x]\n    grow(y)",
        "val y = Array(x)\n    val alias = y\n    grow(alias)",
        "val pair = ([x], 1)\n    grow(pair[0])",
        "val pair = (1, ([x], x))\n    val (_, (y, _)) = pair\n    grow(y)",
        "val pair = (x, x)\n    val alias = pair\n    grow(alias)",
    ):
        src.write_text(f"function grow[T](x: T):\n    {body}\nfunction main():\n    grow(1)\n")
        msg = run(cli, "check", src, error="E_LIMIT").stderr
        assert "grows on each cycle" in msg and "the local type grows here" in msg, msg
        assert "wide.lsyn:2:" in msg and msg.count("the local type grows here") == 1, msg

    # A concrete annotation stops the dependency. If the initializer
    # becomes incompatible, report its real type error on the next pass.
    src.write_text("function grow[T](x: T):\n    val y: List[Int] = [x]\n"
                   "    grow(y)\nfunction main():\n    grow(1)\n")
    msg = run(cli, "check", src, error="E_TYPE").stderr
    assert "grows on each cycle" not in msg and "wide.lsyn:2:" in msg, msg

    src.write_text("function grow[T](x: T):\n    val y = [x]\n    relay(y)\n"
                   "function relay[T](x: T):\n    val z = x\n    grow(z)\n"
                   "function main():\n    grow(1)\n")
    msg = run(cli, "check", src, error="E_LIMIT").stderr
    assert all(f"wide.lsyn:{i}:" in msg for i in (2, 3, 6, 8)), msg

    # Projection must remove the tuple wrapper and select only the
    # requested component. Shadowing must use the inner binding's ID.
    for body, count in (
        ("val pair = (x, [x])\n    grow(pair[0])", 2),
        ("val (y, _) = (x, [x])\n    grow(y)", 2),
        ("val pair = ([x], [1])\n    grow(pair[1])", 3),
        ("val y = [x]\n    if true:\n        val y = [1]\n        grow(y)", 3),
        ("var y = 1\n    y = 2\n    grow([y])", 3),
    ):
        src.write_text(f"function grow[T](x: T):\n    {body}\nfunction main():\n    grow(1)\n")
        assert f"OK: {count} functions" in run(cli, "check", src).stdout

    aliases = "".join(f"    val v{i+1} = v{i}\n" for i in range(4096))
    src.write_text("function grow[T](x: T):\n    val v0 = [x]\n" + aliases +
                   "    grow(v4096)\nfunction main():\n    grow(1)\n")
    msg = run(cli, "check", src, error="E_LIMIT").stderr
    assert "Int to List[Int]" in msg and "wide.lsyn:2:" in msg and "wide.lsyn:4099:5" in msg, msg

    # Only the normalized argument matters, even for an unused slot.
    for alias, count in (("T", 2), ("Int", 3), ("List[T]", None)):
        src.write_text(f"type Alias[T] = {alias}\nfunction recurse[T]():\n"
                       "    recurse::[Alias[T]]()\nfunction main():\n    recurse::[Bool]()\n")
        if count:
            assert f"OK: {count} functions" in run(cli, "check", src).stdout
        else:
            assert "Bool to List[Bool]" in run(cli, "check", src, error="E_LIMIT").stderr

    # Enumerate transitions on three slots. A constant breaks a path.
    # After three steps only a cycle can sustain further depth growth.
    choices = ("1", "a", "b", "c", "[a]", "[b]", "[c]")
    for args in itertools.product(choices, repeat=3):
        depths = [0, 0, 0]
        for step in range(6):
            if step == 3:
                earlier = depths
            depths = [0 if arg == "1" else depths["abc".index(arg.strip("[]"))] + arg.startswith("[")
                      for arg in args]
        growing = depths != earlier
        src.write_text("function walk[A, B, C](a: A, b: B, c: C):\n"
                       f"    walk({', '.join(args)})\nfunction main():\n    walk(1, true, 2)\n")
        result = run(cli, "check", src, error="E_LIMIT" if growing else None)
        assert ("grows on each cycle" in result.stderr) == growing, (args, result.stderr[:500])

        src.write_text("function walk[A, B, C](a: A, b: B, c: C):\n"
                       f"    val pack = ({', '.join(args)})\n"
                       "    val (x, y, z) = pack\n    walk(x, y, z)\n"
                       "function main():\n    walk(1, true, 2)\n")
        result = run(cli, "check", src, error="E_LIMIT" if growing else None)
        assert ("grows on each cycle" in result.stderr) == growing, (args, result.stderr[:500])
        assert ("the local type grows here" in result.stderr) == growing, (args, result.stderr[:500])

    n = 2010
    for kind in ("borrow", "bindings", "indices"):
        mode = "borrow" if kind == "borrow" else "inout"
        params = ", ".join(f"{mode} p{i}: Int" for i in range(n))
        if kind == "borrow":
            body = "    val value = 1"
            args = ["value"] * n
        elif kind == "bindings":
            body = "\n".join(f"    var p{i} = {i}" for i in range(n))
            args = [f"inout p{i}" for i in range(n)]
        else:
            body = f"    var xs = array.fill(1, {n})"
            args = [f"inout xs[{i}]" for i in range(n)]
        setup = f"function consume({params}):\n    pass\nfunction main():\n{body}\n"
        src.write_text(setup + "    consume(" + ", ".join(args) + ")\n")
        run(cli, "check", src)
        if mode == "inout":
            args[-1] = args[0]
            src.write_text(setup + "    consume(" + ", ".join(args) + ")\n")
            assert "conflicting place reserved here" in run(cli, "check", src, error="E_ACCESS").stderr

    # Inner borrows can inspect an outer reservation. On return the
    # outer reservation survives and all inner reservations are gone.
    prefix = """function read(borrow item: Int) -> Int:
    return item
function combine(inout a: Int, b: Int, inout c: Int):
    a += b
    c += 1
function use(i: Int):
    var xs = [1, 2, 3]
"""
    src.write_text(prefix + """    combine(inout xs[0], read(xs[0]), inout xs[1])
    combine(inout xs[0], read(xs[1]), inout xs[1])
    assert xs == [5, 4, 3]
use(0)
""")
    run(cli, "start", src)
    run(cli, "start-jit", src)
    for left, right in (("0", "0"), ("i", "1"), ("1", "i")):
        src.write_text(prefix + f"    combine(inout xs[{left}], read(xs[0]), inout xs[{right}])\n")
        run(cli, "check", src, error="E_ACCESS")


    # A borrow of a parent conflicts with a write into one of its fields.
    # Dynamic indices can coincide. A read of a sibling field is still disjoint.
    mixed = """struct Pair:
    var a: Int
    var b: Int

function move_to(inout a: Int, borrow b: Int):
    a = b

function touch(inout a: Int, borrow b: Pair):
    a = b.b

function use(i: Int):
    var xs = [Pair(1, 2), Pair(3, 4)]
    move_to(inout xs[0].a, xs[0].b)
    touch(inout xs[0].a, xs[1])
    assert xs[0].a == 4

use(1)
"""
    src.write_text(mixed)
    run(cli, "start", src)
    for safe in ("move_to(inout xs[i].a, xs[0].b)", "move_to(inout xs[0].a, xs[i].b)"):
        src.write_text(mixed.replace("touch(inout xs[0].a, xs[1])", safe).replace("use(1)", "use(0)").replace("a == 4", "a == 2"))
        run(cli, "start", src)
        run(cli, "start-jit", src)
    for conflict in ("touch(inout xs[0].a, xs[0])",
                     "touch(inout xs[i].a, xs[0])",
                     "move_to(inout xs[i].a, xs[0].a)",
                     "move_to(inout xs[0].a, xs[i].a)",
                     "move_to(inout xs[0].a, xs[0].a)"):
        src.write_text(mixed.replace("touch(inout xs[0].a, xs[1])", conflict))
        run(cli, "check", src, error="E_ACCESS")

    nested = Path(__file__).parent / "fixtures" / "nested_access.lsyn"
    for mode in ("start", "start-jit"):
        run(cli, mode, nested)
    # The first read is disjoint. Report the second as the conflicting one.
    src.write_text(nested.read_text().replace("load(xs[i].pair.a, xs[j].pair.a,", "load(xs[i].pair.a, xs[j].pair.b,"))
    error = run(cli, "check", src, error="E_ACCESS").stderr
    line = next(line for line in src.read_text().splitlines() if "load(xs[" in line)
    assert f":{line.index('pair.b') + 6}" in error.split("conflicting place reserved here:")[1].splitlines()[0], error

    # Grow both vectors while retaining the parameter, constructed value,
    # block argument and a local result across many branch joins.
    lines = ["function branch(n: Int) -> Int:", "    val saved = (n, true, n, false, n, n)",
             "    val result = do:", "        var k = n"]
    for i in range(32):
        lines.extend([f"        if k == {i}:", "            k += 1"])
    lines.extend(["        k", "    val (a, b, c, d, e, f) = saved",
                  "    assert b and not d", "    return a + c + e + f + result",
                  "function probe() -> Int:", "    return branch(1) + branch(42)",
                  "assert probe() == 246"])
    src.write_text("\n".join(lines) + "\n")
    for mode in ("run", "jit"):
        assert run(cli, mode, src, "probe").stdout == "246\n"
    run(cli, "build", src, app)
    run(app)

    # Full replay of a nested iterator chain under the default session budget.
    src.write_text("from std import iter\nfunction increment(n: Int) -> Int:\n    return n + 1\n"
                   "function probe() -> Int:\n    val source = range(4)" +
                   " |> iter.map(it, increment)" * 8 +
                   "\n    return iter.fold(source, 0, (a, x) => a + x)\n")
    reports = [line for line in session_check().splitlines() if line.startswith("OK:")]
    assert len(reports) == 2 and ", 0 checked," in reports[1], reports
