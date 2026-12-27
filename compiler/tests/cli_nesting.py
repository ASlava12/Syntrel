"""Grouping must not consume recursion depth or change expression semantics."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, output=None, stdin="", error=None, stack=None):
    cmd = [cli, *args]
    if stack:
        cmd = ["/bin/sh", "-c", f'ulimit -S -s {stack} && exec "$@"', "test", *cmd]
    p = subprocess.run(cmd, text=True, input=stdin, capture_output=True, timeout=30)
    assert p.returncode == int(error is not None), (args, p.returncode, p.stderr[:400])
    assert (error in p.stderr if error else not p.stderr), (args, p.stderr[:400])
    if output is not None:
        assert p.stdout == output, (args, p.stdout[:400])
    return p


def group(text, count=1000):
    return "(" * count + text + ")" * count


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "nested.lsyn"
    binary = Path(work) / "nested"
    # The outermost pair can be the parameter list for a callable whose
    # only argument is a tuple. The innermost pair can itself be a tuple.
    src.write_text(f"""function apply(f: {group('(Int, Int)')} -> Int effects []) -> Int:
    return f({group('(20, 22)')})

function add(t: {group('(Int, Int)')}) -> Int:
    val (a, b) = t
    return {group('a + b')}

function answer() -> {group('Int', 100000)}:
    return {group('apply(add)', 100000)}

@entry
function main() -> ExitStatus:
    assert answer() == 42
    assert {group('f"score={answer()}"')} == "score=42"
    return ExitStatus(0)
""")
    for mode in ("run", "jit"):
        run(mode, src, "answer", output="42\n")
    for mode in ("start", "start-jit"):
        run(mode, src, output="")
    run("build", src, binary)
    subprocess.run([binary], check=True, timeout=15)

    cell = "(" * 10000 + "\n20 + 22\n" + ")" * 10000 + "\n\n"
    cell += group("(1,)") + "\n" + group("()") + "\n"
    cell += "val f: (Int) -> Int effects [] = " + group("(x) => x + 1") + "\nf(41)\n"
    cell += group("((10 + 1) * 2, (5, 6))") + "\n:quit\n"
    for flags in ([], ["--jit"]):
        run("repl", *flags, stdin=cell, output="42\n(1,)\n42\n(22, (5, 6))\n")

    # The caller stack can be much smaller than the unmatched prefix.
    # A complete cell collapses the groups before the expression check.
    for size in (512, 2048):
        run("repl", stdin=cell, output="42\n(1,)\n42\n(22, (5, 6))\n", stack=size)

    signature = f"function ident(x: {group('Int')}) -> Int:"
    run("repl", stdin=signature + "\n    return x\n\n:help ident\n:quit\n",
        output=signature + "\n")

    # Preserve the input position for errors in the middle and at the end.
    prefix = "function answer() -> Int:\n    return "
    src.write_text(prefix + group("missing") + "\n")
    assert ":2:1012" in run("check", src, error="error[E_NAME]").stderr
    src.write_text(prefix + "(" * 1000 + "1" + ")" * 999 + "]\n")
    assert ":2:2012" in run("check", src, error="mismatched closing delimiter").stderr
    src.write_text(prefix + "(" * 1000 + "1\n")
    run("check", src, error="unclosed delimiter")

    # Both chains used to overflow the compiler stack, including at the
    # normal 8 MiB setting for addition. The result must not be duplicated.
    ident = "function ident(x: Int) -> Int:\n    return x\n\n"
    calls = "ident(" * 248 + "42" + ")" * 248
    for expr, expected in [(calls, "42"), ("1 + " * 248 + "1", "249")]:
        src.write_text(ident + prefix + expr + "\n")
        for size in (512, 8192):
            run("run", src, "answer", output=expected + "\n", stack=size)
        run("check", "--session", src, stdin="\n:quit\n", stack=512)
    src.write_text(ident + prefix + calls.replace("42", "true") + "\n")
    run("check", src, error="error[E_TYPE]", stack=512)
    # Consecutive prefixes occupy one level, with distinct source sites.
    src.write_text("function answer() -> Bool:\n    return " + "not " * 10000 + "true\n")
    for mode in ("run", "jit"):
        run(mode, src, "answer", output="true\n", stack=512)
    src.write_text(prefix + "- " * 10001 + "42\n")
    run("run", src, "answer", output="-42\n", stack=512)
    src.write_text(prefix + "~ " * 10000 + "true\n")
    assert ":2:20010" in run("check", src, error="error[E_TYPE]", stack=512).stderr
    src.write_text("""distinct type Percent = UInt[8] where value <= - - 100
const VALUE = - ~ + 3
function twice(x: Float[32]) -> Float[32]:
    return x + - - 1.5
function touch(inout counter: Int) -> Bool:
    counter += 1
    return true
function answer(x: Int) -> Int:
    requires not not x >= 0
    ensures not not result >= 0
    return - - x
var calls = 0
assert not not touch(inout calls)
assert not not (true or touch(inout calls))
assert calls == 1
assert VALUE == 4
assert answer(42) == 42
assert twice(1.5) == 3.0
assert - - 2 ** 2 == 4
assert - ~ + 3 == 4
assert (9, 8)[- - 1] == 8
""" + "assert " + "not " * 501 + "false\n" + "assert " + "~ " * 512 + "42 == 42\n")
    for mode in ("start", "start-jit"):
        run(mode, src, output="")
    run("build", src, binary)
    subprocess.run([binary], check=True, timeout=15)
    run("check", "--session", src, stdin="\n:quit\n")
    # Cancelling two signs would hide a checked overflow at the inner sign.
    src.write_text("""function negate(x: Int[8]) -> Int[8]:
    return - - x
ignore negate(-128)
""")
    for mode in ("start", "start-jit"):
        assert ":2:14" in run(mode, src, error="error[E_OVERFLOW]").stderr
    run("build", src, binary)
    failed = subprocess.run([binary], text=True, capture_output=True, timeout=15)
    assert failed.returncode and "E_OVERFLOW" in failed.stderr and ":2:14" in failed.stderr, failed
    for flags in ([], ["--jit"]):
        run("repl", *flags, stdin="not " * 500 + "true\n:quit\n", output="true\n")

    # A shared native budget guard still charges each operator and
    # identifies the first unpaid operation from the inside out.
    src.write_text("""function invert(x: Bool) -> Bool:
    return not not not not not x
assert invert(false)
""")
    for steps, column in enumerate((28, 24, 20, 16, 12, 5), start=2):
        for mode in ("start", "start-jit"):
            diagnostic = run(mode, "--steps", str(steps), src, error="error[E_LIMIT]").stderr
            assert f":2:{column}" in diagnostic, diagnostic
    run("build", "--steps", "4", src, binary)
    failed = subprocess.run([binary], text=True, capture_output=True, timeout=15)
    assert failed.returncode and "E_LIMIT" in failed.stderr and ":2:20" in failed.stderr, failed
    for mode in ("start", "start-jit"):
        run(mode, "--steps", "11", src, output="")
    src.write_text("""function invert(x: UInt[8]) -> UInt[8]:
    return ~ ~ ~ ~ ~ x
assert invert(0) == 255
""")
    for mode in ("start", "start-jit"):
        diagnostic = run(mode, "--steps", "4", src, error="error[E_LIMIT]").stderr
        assert ":2:16" in diagnostic, diagnostic
        run(mode, src, output="")

    # Cover the parser's per-file import check independently of graph size.
    (src.parent / "lib.lsyn").write_text("public function read() -> Int:\n    return 17\n")
    imports = "".join(f"import lib as item{i}\n" for i in range(4097))
    src.write_text(imports + prefix + "item4096.read()\n")
    run("run", src, "answer", output="17\n")
    name = "Long" + "x" * 550
    src.write_text(f"type {name} = Int\nfunction answer() -> {name}:\n    return 42\n")
    run("run", src, "answer", output="42\n")

    # Dependency depth and the size of the expanded type are independent.
    for generic in ("", "[T]"):
        chain = "".join(f"type A{i:05}{generic} = A{i+1:05}{generic}\n" for i in range(10000))
        root = "A00000" + generic.replace("T", "Int")
        end = "T" if generic else "Int"
        final = f"type A10000{generic} = "
        src.write_text(chain + final + end + f"\nfunction answer() -> {root}:\n    return 42\n")
        run("run", src, "answer", output="42\n", stack=512)
        src.write_text(chain + final + "A00000" + generic + "\n")
        cycle = run("check", src, error="error[E_TYPE]", stack=512)
        assert ":10001:1" in cycle.stderr and "type declared here" in cycle.stderr, cycle.stderr[:400]
        src.write_text(chain + final + "Missing\n")
        assert ":10001:1" in run("check", src, error="error[E_NAME]", stack=512).stderr

    (src.parent / "lib.lsyn").write_text("public type Value = Int\n")
    src.write_text("""import lib as data
type T = Text
type Identity[T] = T
type Item = Identity[data.Value]
struct Box:
    left: Item
    right: Item
enum Choice:
    Both(pair: Box)
    One(value: Item)
function answer() -> Int:
    val pair = Box(20, 22)
    return pair.left + pair.right
""")
    run("run", src, "answer", output="42\n")
    src.write_text("type First = Second\nstruct Second:\n    field: First\n")
    run("check", src, error="recursive by-value nominal type")
    src.write_text("type Full = Array[Int, 4095]\ntype Copy = Full\n")
    run("check", src)
    src.write_text("type Larger = Array[Int, 4096]\ntype Matrix = Array[Array[Int, 64], 64]\n")
    run("check", src)
    src.write_text("type TooBig = Array[Int, 4294967296]\n")
    run("check", src, error="error[E_LIMIT]")

    # Size expression trees against the stack available to the caller.
    # Retry large recursive passes without publishing a partial session.
    for depth, stack in ((300, 512), (1200, 8192)):
        calls = "ident(" * depth + "42" + ")" * depth
        src.write_text(ident + prefix + calls + "\n")
        run("run", src, "answer", output="42\n", stack=stack)
        session = run("check", "--session", src, stdin="\n:quit\n", stack=stack)
        assert session.stdout.count("OK: 2 functions") == 2, session.stdout[:300]
        if depth == 300:
            run("jit", src, "answer", output="42\n", stack=stack)
            src.write_text(ident + prefix + calls + "\nassert answer() == 42\n")
            run("build", src, binary, stack=stack)
            subprocess.run([binary], check=True, timeout=15)
        src.write_text(ident + prefix + calls.replace("42", "true") + "\n")
        run("check", src, error="error[E_TYPE]", stack=stack)
    src.write_text(ident + prefix + "ident(" * 10000 + "42" + ")" * 10000 + "\n")
    run("check", src, error="error[E_LIMIT]", stack=512)
    condition = "ident(" * 300 + "x" + ")" * 300
    src.write_text(ident + "function test(x: Int) -> Int:\n    requires " + condition +
                   " >= 0\n    return x\nassert test(42) == 42\n")
    run("start", src, stack=512, output="")

    # Each outer header changes on a back edge. Rebuilding every inner
    # fixed point from zero used to exhaust two million visits at depth 19.
    def loops(depth, indent, before, kind):
        if not depth:
            return indent + "pass\n"
        name = f"result{depth}"
        head = "while flag" if kind == "while" else f"for item{depth} in [1, 2]"
        inner = indent + "    "
        consume = inner + f"ignore {name}\n"
        return (indent + f"var {name}: Result[Int, Bool] = Ok(1)\n" +
                indent + f"ignore {name}\n" + indent + head + ":\n" +
                (consume if before else "") + loops(depth - 1, inner, before, kind) +
                ("" if before else consume) + inner + f"{name} = Ok(2)\n" +
                (inner + "continue\n" if before else "") + indent + f"ignore {name}\n")

    for kind in ("while", "for"):
        for before in (False, True):
            body = loops(20, "    ", before, kind)
            src.write_text("function work(flag: Bool):\n" + body)
            run("check", src)
    # New incoming obligations must reach a previously solved inner loop.
    for action, error in (("pending = Err(true)", "E_MUST_USE"),
                          ("consume(take text)", "E_MOVE")):
        src.write_text("""function consume(take value: Text):
    pass
function check_loop(flag: Bool):
    var pending: Result[Int, Bool] = Ok(1)
    ignore pending
    val text = "once"
    while flag:
""" + loops(19, "        ", False, "while") +
                       "        " + action + "\n        continue\n    ignore pending\n")
        run("check", src, error="error[" + error + "]")

    # The same cleanup used to exceed both the result analysis and
    # lowering budgets. The return value must travel along the chosen edge.
    src.write_text("function probe(n: Int) -> Int:\n    defer:\n" +
                   "        assert n >= 0\n" * 521 +
                   "".join(f"    if n == {i}:\n        return {i}\n" for i in range(1000)) +
                   "    return 1001\n")
    run("run", src, "probe", "998", output="998\n")
    run("run", src, "probe", "2000", output="1001\n")
    assert ":3:9" in run("run", src, "probe", "-1", error="error[E_ASSERT]").stderr

    # The same workload inside a branch must share both the ownership
    # transfer and the generated cleanup across all early return edges.
    body = src.read_text().splitlines()
    src.write_text(body[0] + "\n    if n != -2:\n" +
                   "".join("    " + line + "\n" for line in body[1:]) + "    return -2\n")
    for n, expected in ((-2, -2), (998, 998), (2000, 1001)):
        run("run", src, "probe", str(n), output=f"{expected}\n")
    assert ":4:13" in run("run", src, "probe", "-1", error="error[E_ASSERT]").stderr

    # Sibling frames, changing defer prefixes, propagation and loop exits
    # must keep their own continuations and pass the current inout values.
    src.write_text("""function maybe(n: Int) -> Result[Int, Bool]:
    if n == 0:
        return Err(true)
    return Ok(n)
function step(inout x: Int, n: Int) -> Result[Int, Bool]:
    defer:
        x = x * 10 + 1
    if n >= 0:
        defer:
            x = x * 10 + 2
        if n == 0:
            return Ok(maybe(n)?)
        x += 2
        if n == 1:
            return Ok(x)
        defer:
            x = x * 10 + 3
        if n == 2:
            return Ok(x + 1)
        return Ok(x + 2)
    else:
        defer:
            x = x * 10 + 4
        if n == -1:
            return Ok(x + 3)
        x += 1
        return Ok(x + 4)
function probe(n: Int) -> (Int, Int):
    var x = 1
    val before = step(inout x, n)
    return match before:
        case Ok(v):
            (v, x)
        case Err(_):
            (-1, x)
function loop(inout x: Int, n: Int) -> Int:
    defer:
        x = x * 10 + 1
    var i = 0
    while i < 3:
        defer:
            x = x * 10 + 2
        i += 1
        if i == 1:
            continue
        if n == 1:
            return x
        if n == 2:
            return x + 1
        break
    return x
@test
function cases():
    assert probe(0) == (-1, 121)
    assert probe(1) == (3, 321)
    assert probe(2) == (4, 3321)
    assert probe(3) == (5, 3321)
    assert probe(-1) == (4, 141)
    assert probe(-2) == (6, 241)
    var x = 1
    assert loop(inout x, 1) == 12
    assert x == 1221
    x = 1
    assert loop(inout x, 2) == 13
    assert x == 1221
    x = 1
    assert loop(inout x, 0) == 122
    assert x == 1221
""")
    for mode in ("--both", "--aot"):
        run("test", mode, src)

    # All 64 exits cross six nested defers. Compute the expected digits
    # independently for each path, including the value before unwinding.
    lines = ["function choose(inout trace: Int, n: Int) -> Int:"]
    checks = ["@test", "function cases():", "    var trace = 0"]

    def return_tree(depth, base, pad, trail):
        digit = base % 7 + 1
        lines.extend([pad + "defer:", pad + f"    trace = trace * 10 + {digit}"])
        trail = [digit] + trail
        if depth:
            middle = base + (1 << depth)
            lines.append(pad + f"if n < {middle}:")
            return_tree(depth - 1, base, pad + "    ", trail)
            lines.append(pad + "else:")
            return_tree(depth - 1, middle, pad + "    ", trail)
            return
        lines.extend([pad + f"if n == {base}:", pad + "    return trace",
                      pad + "trace += 2", pad + "return trace + 1"])
        for n in (base, base + 1):
            start = n % 9
            after = start + 2 * (n - base)
            checks.extend([f"    trace = {start}",
                           f"    assert choose(inout trace, {n}) == {after + n - base}"])
            for action in trail:
                after = after * 10 + action
            checks.append(f"    assert trace == {after}")

    return_tree(5, 0, "    ", [])
    src.write_text("\n".join(lines + checks) + "\n")
    for mode in ("--both", "--aot"):
        run("test", mode, src)

    # Break, continue and return have different continuations even when
    # their live slots and registered actions match.
    src.write_text("""function walk(inout trace: Int, n: Int) -> Int:
    defer:
        trace = trace * 10 + 9
    var i = 0
    while i < 3:
        i += 1
        defer:
            trace = trace * 10 + i
        if n == 0:
            continue
        if n == 1:
            break
        if n == 2:
            return trace + i
        trace += 1
        if n == 3:
            continue
        if n == 4:
            break
        if n == 5:
            return trace + i
    return trace
function result(n: Int) -> (Int, Int):
    var trace = 0
    val value = walk(inout trace, n)
    return (value, trace)
@test
function edges():
    assert result(0) == (123, 1239)
    assert result(1) == (1, 19)
    assert result(2) == (1, 19)
    assert result(3) == (1233, 12339)
    assert result(4) == (11, 119)
    assert result(5) == (2, 119)
    assert result(6) == (1233, 12339)
""")
    for mode in ("--both", "--aot"):
        run("test", mode, src)

    # Every pair of branches has a different destination, but all 1000
    # exits share a large prefix. A continue reaches the next iteration.
    src.write_text("function probe(n: Int) -> Int:\n    var i = 0\n    var trace = 0\n"
                   "    while i < 2:\n        i += 1\n        defer:\n"
                   "            trace = trace * 10 + i\n" + "            assert n >= 0\n" * 521 +
                   "".join(f"        if n == {i}:\n            {'continue' if i % 2 else 'break'}\n"
                           for i in range(1000)) +
                   "        break\n    return trace\n")
    for n, expected in ((0, 1), (1, 12), (998, 1), (999, 12), (1000, 1)):
        run("run", src, "probe", str(n), output=f"{expected}\n")
    assert ":8:13" in run("run", src, "probe", "-1", error="error[E_ASSERT]").stderr

    # Reuse of the continue transfer must not hide a break that drops
    # unvisited results, or a fresh obligation on another exit.
    src.write_text("""function bad(xs: List[Result[Int, Bool]], flag: Bool):
    for item in xs:
        defer:
            ignore item
        if flag:
            continue
        break
""")
    msg = run("check", src, error="error[E_MUST_USE]").stderr
    assert "unvisited" in msg and ":7:9" in msg, msg
    for action in ("continue", "break"):
        src.write_text(f"""function bad(flag: Bool, second: Bool):
    while flag:
        var pending: Result[Int, Bool] = Ok(0)
        ignore pending
        defer:
            assert true
        if second:
            {action}
        pending = Err(false)
        {action}
""")
        assert ":10:9" in run("check", src, error="error[E_MUST_USE]").stderr

    # The inner loop's break must not skip the outer loop's defer.
    # A second defer is registered only on the later inner paths.
    nested = """function nested(inner: Int, outer: Int) -> Int:
    var trace = 0
    for i in [1, 2]:
        defer:
            trace = trace * 10 + i
        for j in range(3, 5):
            defer:
                trace = trace * 10 + j
            if inner == 0:
                break
            if inner == 1:
                continue
            defer:
                trace = trace * 10 + 5
            if inner == 2:
                break
            if inner == 3:
                continue
            trace = trace * 10 + 6
            if inner == 4:
                break
            continue
        if outer == 0:
            break
        if outer == 1:
            continue
        trace = trace * 10 + 7
        if outer == 2:
            break
        continue
    return trace
@test
function nested_edges():
"""
    for inner, digits in enumerate(("3", "34", "53", "5354", "653", "653654")):
        for outer in range(4):
            prefix = digits + ("7" if outer >= 2 else "")
            expected = prefix + "1" + (prefix + "2" if outer % 2 else "")
            nested += f"    assert nested({inner}, {outer}) == {expected}\n"
    src.write_text(nested)
    for mode in ("--both", "--aot"):
        run("test", mode, src)

    # Later exits can have additional actions or different incoming values.
    src.write_text("""function step(inout x: Int, n: Int) -> Int:
    defer:
        x = x * 10 + 1
    if n == 0:
        return x
    x += 2
    if n == 1:
        return x + 1
    defer:
        x = x * 10 + 3
    if n == 2:
        return x + 2
    return x + 3
function probe(n: Int) -> (Int, Int):
    var x = 1
    val before = step(inout x, n)
    return (before, x)
function maybe(n: Int) -> Result[Int, Bool]:
    if n == 0:
        return Err(true)
    return Ok(n)
function test(inout x: Int, n: Int) -> Result[Int, Bool]:
    defer:
        x += 2
    return Ok(maybe(n)?)
@test
function cases():
    assert probe(0) == (1, 11)
    assert probe(1) == (4, 31)
    assert probe(2) == (5, 331)
    assert probe(3) == (6, 331)
    var x = 1
    assert test(inout x, 0) == Err(true)
    assert x == 3
    assert test(inout x, 1) == Ok(1)
    assert x == 5
""")
    for mode in ("--both", "--aot"):
        run("test", mode, src)
    src.write_text("""function bad(flag: Bool):
    var pending: Result[Int, Bool] = Ok(0)
    ignore pending
    defer:
        assert true
    if flag:
        return
    pending = Err(false)
    return
""")
    assert ":9:5" in run("check", src, error="error[E_MUST_USE]").stderr

    # A successful return in the same nested scope cannot discharge
    # an obligation created only along the next path.
    src.write_text("""function bad(flag: Bool, second: Bool):
    if flag:
        var pending: Result[Int, Bool] = Ok(0)
        ignore pending
        defer:
            assert true
        if second:
            return
        pending = Err(false)
        return
""")
    assert ":10:9" in run("check", src, error="error[E_MUST_USE]").stderr

    # A local return via ? and deferred cleanup must still be replayed.
    src.write_text("""function stop() -> Result[Unit, Bool]:
    return Err(true)
function work(flag: Bool) -> Result[Unit, Bool]:
    var pending: Result[Int, Bool] = Ok(1)
    ignore pending
    while flag:
        defer:
            ignore pending
        val local = do -> Result[Unit, Bool]:
            while flag:
                stop()?
                break
            Ok(())
        pending = Err(true)
        local?
    return Ok(())
assert work(true) == Err(true)
""")
    run("start", src, output="")
    src.write_text(src.read_text().replace("        defer:\n            ignore pending\n", ""))
    run("check", src, error="error[E_MUST_USE]")

    # The first outer iteration enters the inner loop with parent handled.
    # The next one must revisit its return edge with parent pending.
    src.write_text("""function check_edge(flag: Bool):
    var parent: Result[Int, Bool] = Ok(0)
    ignore parent
    while flag:
        var inner: Result[Int, Bool] = Ok(1)
        ignore inner
        while flag:
            ignore inner
            if flag:
                return
            inner = Err(false)
        ignore inner
        ignore parent
        parent = Err(true)
    ignore parent
""")
    error = run("check", src, error="error[E_MUST_USE]").stderr
    assert "'parent'" in error and ":10:17" in error, error
    src.write_text(src.read_text().replace("                return", "                ignore parent\n                return"))
    run("check", src)
