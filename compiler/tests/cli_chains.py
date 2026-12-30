"""Left folds preserve evaluation, context, operator sites and cache identity."""
from pathlib import Path
import operator
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, output=None, stdin="", error=None, small=False):
    cmd = [cli, *args]
    if small:
        cmd = ["/bin/sh", "-c", 'ulimit -S -s 512 && exec "$@"', "test", *cmd]
    p = subprocess.run(cmd, text=True, input=stdin, capture_output=True, timeout=60)
    assert p.returncode == int(error is not None), (args, p.returncode, p.stderr[:500])
    assert (error in p.stderr if error else not p.stderr), (args, p.stderr[:500])
    if output is not None:
        assert p.stdout == output, (args, p.stdout[:300])
    return p


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "fold.lsyn"
    binary = Path(work) / "fold"
    postfix = (Path(__file__).parent / "fixtures" / "postfix_chains.lsyn").read_text()
    for code in (postfix, postfix.replace("value??", "((value?)?)")
                                .replace("row?.fields", "(row?).fields")
                                .replace("items?[", "(items?)[")
                                .replace("fn?(", "(fn?)(")):
        src.write_text(code)
        run("start", src, output="")
        run("start-jit", src, output="")
        run("build", src, binary)
        subprocess.run([binary], check=True, timeout=10)
    src.write_text("function read(x: Option[Text]) -> Option[Text]:\n    return Some(x??.ascii_lower())\n")
    assert ":2:19" in run("check", src, error="error[E_PROPAGATE]").stderr
    for fallback in ("42", "other", "false", '"text"'):
        src.write_text(f"function read(x: Option[Int]) -> Int:\n    return x ?? {fallback}\n")
        diagnostic = run("check", src, error="error[E_SYNTAX]").stderr
        assert "value_or_else" in diagnostic and "recover" in diagnostic
    src.write_text(f"""distinct type Small = UInt[8] where value >= 1 and value <= 57 + 3 - 10 and value > 0

function next(inout i: Int) -> Int:
    i += 1
    return i

function bump(inout i: Int) -> Bool:
    i += 1
    return true

function arithmetic(x: Int) -> Int:
    return x{" - 3 + 1" * 512}

function logic(x: Bool) -> Bool:
    return x{" and x" * 320} or false or false

@entry
function main() -> ExitStatus:
    val total =
        1 + # keep precedence
        2 *
        3
    assert total == 7
    var subtotal = 2
    subtotal +=
        3
    assert subtotal == 5
    val widened = subtotal as
        Int
    assert widened == 5
    val size = "ёж" # Unicode source
        .encode_utf8()

        # Member selectors do not open a new suite.
        .byte_length()
    if size == 4 and
        total == 7:
        assert "ab" +
            "c" == "abc"
    else:
        assert false
    assert arithmetic(4096) == 3072
    assert logic(true)
    assert not logic(false)
    var i = 0
    assert next(inout i) - next(inout i) + next(inout i) == 2
    assert i == 3
    assert true and bump(inout i) and bump(inout i) and true
    assert true or bump(inout i) or bump(inout i)
    assert not (true and false and bump(inout i))
    assert not (true{" and true" * 129} and bump(inout i) and false{" and true" * 130} and bump(inout i))
    assert false{" or false" * 130} or bump(inout i){" or false" * 129} or bump(inout i)
    assert i == 7
    assert 20 - 3 - 2 * 4 + 1 == 10
    assert 48 // 4 * 3 % 7 == 1
    assert (32 >> 2 << 1) == 16
    assert (1 | 2 | 4) == 7
    assert 64.0 / 4.0 / 2.0 == 8.0
    val half: Float[32] = 0.5
    val mixed = 1.0 + 2.0 - 0.5 + half
    assert mixed == half * 6.0
    val narrow: UInt[8] = 15
    assert narrow + 3 - 1 + 1 == 18
    assert 1 + 2 + 3 + narrow - 1 == 20
    assert 8 // 4 * narrow == 30
    assert (1 | 2 | narrow) == 15
    val fixed: UInt[8] = 1 + 2 + 3
    assert fixed == 6
    val signed: Int[8] = 12
    assert -128 + 1 + signed == -115
    val wrap: Wrapping[UInt[8]] = 5
    assert (128 * 2) + wrap == 5
    assert wrap + 128 * 2 == 5
    assert ((1 << 8) | wrap) == 5
    assert (wrap | (2 ** 8)) == 5
    val capped: Saturating[UInt[8]] = 0
    assert ((1 << 8) | capped) == 255
    assert (capped | (2 ** 8)) == 255
    assert narrow + 2 * 3 == 21
    assert (1 + 2) * narrow == 45
    assert 1 + 2 * 3 + narrow == 22
    assert 1 + (0 + 1 + 2) * 2 + narrow == 22
    assert (1 + 2 + 3) * narrow == 90
    assert ((15 & 7) ^ (2 | 4)) + narrow == 16
    assert (-128 + 1) * 1 + signed == -115
    assert (19 % 5 + 2) < narrow
    assert "a" + "b" + "c" == "abc"
    assert [1] + [2] + [3] == [1, 2, 3]
    assert (8, 9)[1 + 1 - 1] == 9
    return ExitStatus(0)
""")
    for mode in ("start", "start-jit"):
        run(mode, src, output="")
    run("build", src, binary)
    subprocess.run([binary], check=True, timeout=20)

    # Leading stages share one logical line without changing the enclosing block.
    stages = """\
from std import iter, list
function normalized(value: Option[Text]) -> Option[Text]:
    val label = value?
        .ascii_lower()
        |> (s => s + "!")
    return Some(label)
function inc(n: Int) -> Int:
    return n + 1
function read(n: Int) -> Option[Int]:
    return Some(n)
function checked(n: Int) -> Option[Int]:
    val answer = n
        |> read?
        |> inc
    return Some(answer)
val items = [1, 2, 3]
  |> iter.map(it, inc) # items

  # Fold only after mapping.
  |> list.collect
assert items == [2, 3, 4]
assert checked(1) == Some(2)
assert normalized(Some("AbC")) == Some("abc!")
assert normalized(None) == None
"""
    for newline in ("\n", "\r\n"):
        src.write_bytes(stages.replace("\n", newline).encode())
        for mode in ("start", "start-jit"):
            run(mode, src, output="")
        run("build", src, binary)
        subprocess.run([binary], check=True, timeout=10)
    src.write_text("val x = 1 < 2\n    |> f\n")
    diagnostic = run("check", src, error="error[E_SYNTAX]").stderr
    assert ":2:5" in diagnostic and "pipeline boundary" in diagnostic

    src.write_bytes(b"function answer() -> Int:\r\n    return 40 +\r\n        2\r\n")
    run("run", src, "answer", output="42\n")
    for fragment in ("val x = 1 +\n2", "val x = 1 +\n    # no operand",
                     "val x = 1\n|> f", "val x = 1\n    | 2",
                     "function f():\n    |> g", "function f():\n    return 1\n    |> g",
                     "val x = 1\n.method()", "val x = 1\n    method()",
                     "function f():\n    return 1 +\n2"):
        src.write_text(fragment + "\n")
        run("check", src, error="error[E_SYNTAX]")
    src.write_text("val x = 1 +\n    2 +\n    true\n")
    assert ":3:5" in run("check", src, error="error[E_TYPE]").stderr

    for typ, expression, answer in [
        ("Int", "0" + " - 1" * 10000, "-10000"),
        ("Bool", "true" + " and true" * 10000, "true"),
        ("Bool", "false" + " or false" * 10000, "false"),
    ]:
        src.write_text(f"function answer() -> {typ}:\n    return {expression}\n")
        run("run", src, "answer", output=answer+"\n", small=True)

    src.write_text("function answer() -> UInt[8]:\n    val level: UInt[8] = 4\n"
                   "    val y = " + "0 + " * 10000 + "level\n    return y\n")
    run("run", src, "answer", output="4\n", small=True)
    src.write_text("function answer() -> UInt[8]:\n    val flags: UInt[8] = 4\n"
                   "    val mask = (1" + " << 1 >> 1" * 5000 + ") | flags\n    return mask\n")
    run("run", src, "answer", output="5\n", small=True)

    # The optional live-byte budget fits a batch of partial strings, but
    # cannot hold every prefix of the 1,025-byte result simultaneously.
    src.write_text("function join(x: Text) -> Text:\n    return x" + " + x" * 1024 + "\n")
    for mode in ("run", "jit"):
        run(mode, "--blob-live-bytes", "200000", src, "join", "a", output='"' + "a" * 1025 + '"\n')

    # Independent arithmetic oracle. All inner results are positive, so
    # either operand order is valid even for // and %.
    ops = {"+": operator.add, "-": operator.sub, "*": operator.mul,
           "//": operator.floordiv, "%": operator.mod, "&": operator.and_,
           "|": operator.or_, "^": operator.xor}
    lines, answers = ["val anchor: Int[16] = 4"], []
    for inner, compute in ops.items():
        term, value = f"(7 {inner} 2)", compute(7, 2)
        for outer, combine in ops.items():
            for expression, answer in ((f"{term} {outer} anchor", combine(value, 4)),
                                       (f"anchor {outer} {term}", combine(4, value))):
                lines.extend([f":type {expression}", expression])
                answers.extend(["Int[16]", str(answer)])
    lines.append("val flags: UInt[8] = 165")
    for bit in range(8):
        lines.append(f"val bit{bit}: UInt[16] = {bit}")
        for expression, expected in (
            (f"flags & ~(1 << bit{bit})", 165 & ~(1 << bit)),
            (f"(1 << bit{bit}) | flags", (1 << bit) | 165),
            (f"flags ^ (2 ** bit{bit})", 165 ^ (2 ** bit)),
            (f"(128 >> bit{bit}) & flags", (128 >> bit) & 165),
        ):
            lines.extend([f":type {expression}", expression])
            answers.extend(["UInt[8]", str(expected)])
    for flags in ([], ["--jit"]):
        run("repl", *flags, stdin="\n".join(lines + [":quit", ""]), output="\n".join(answers) + "\n")
        error = run("repl", *flags, stdin="val x: UInt[8] = 4\nx + (2 // 0)\nx + 2 * 3\n:quit\n",
                    error="E_DIVIDE_ZERO", output="10\n")
        assert "<repl:2>:1:8" in error.stderr
        run("repl", *flags, stdin='val x = 1 +\n    2 * 3\n\nx\n"ёж".\n    encode_utf8()\n    .byte_length()\n\n', output="7\n4\n")
        run("repl", *flags, stdin="from std import iter\nval x = range(5) |>\n"
            "    iter.skip(it, 1)\n    |> iter.nth(it, 0)\n\nx\n", output="Option[Int].Some(value = 1)\n")
        run("repl", *flags, stdin="val partial = 1 +\n", error="error[E_SYNTAX]")
        run("repl", *flags, stdin="1000" + " - 1" * 500 + "\n:quit\n", output="500\n")

    prefix = "function answer() -> Int:\n    return 1" + " + 1" * 500
    src.write_text(prefix + " - true\n")
    assert ":2:2016" in run("check", src, error="error[E_TYPE]").stderr
    src.write_text("function answer() -> UInt[8]:\n    val x: UInt[8] = 249\n    return x + 1 + 6 - 1\n")
    for mode in ("run", "jit"):
        assert ":3:18" in run(mode, src, "answer", error="E_OVERFLOW").stderr

    for expression, column in [("255 + 1 + x", 17), ("1 - 2 + x", 15),
                               ("(128 * 2) // 2 + x", 18), ("x + (255 * 2 - 254)", 22),
                               ("(1 << 8) | x", 16), ("x + (2 ** 8)", 20)]:
        src.write_text(f"function answer() -> UInt[8]:\n    val x: UInt[8] = 4\n    val y = {expression}\n    return y\n")
        for mode in ("run", "jit"):
            assert f":3:{column}" in run(mode, src, "answer", error="E_OVERFLOW").stderr

    for expression, code in [("1 << -1", "E_SHIFT"), ("2 ** -1", "E_ASSERT")]:
        src.write_text(f"function answer() -> UInt[8]:\n    val x: UInt[8] = 4\n    val y = x + ({expression})\n    return y\n")
        for mode in ("run", "jit"):
            assert ":3:20" in run(mode, src, "answer", error=code).stderr

    for expression, code in [("x << 8", "E_OVERFLOW"), ("x >> -1", "E_SHIFT"),
                             ("x << 1 << 8", "E_OVERFLOW"), ("x << 1 >> -1", "E_SHIFT")]:
        src.write_text(f"function answer() -> UInt[8]:\n    val x: UInt[8] = 4\n    return {expression}\n")
        for mode in ("run", "jit"):
            assert ":3:" in run(mode, src, "answer", error=code).stderr
