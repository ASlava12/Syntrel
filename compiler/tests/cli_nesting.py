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
    src = Path(work) / "nested.lang"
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
    src.write_text(prefix + "not " * 10000 + "true\n")
    run("check", src, error="error[E_LIMIT]", stack=512)

    # Cover the parser's per-file import check independently of graph size.
    (src.parent / "lib.lang").write_text("public function read() -> Int:\n    return 17\n")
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

    (src.parent / "lib.lang").write_text("public type Value = Int\n")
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
