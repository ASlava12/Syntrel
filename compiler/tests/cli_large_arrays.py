"""Large fixed arrays use shared immutable slots, without a List wire prefix."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, expected="", error=None):
    p = subprocess.run([cli, *args], text=True, capture_output=True, timeout=60)
    assert p.returncode == int(error is not None), (args[:4], p.returncode, p.stderr[:500])
    assert (error in p.stderr if error else not p.stderr), (args[:4], p.stderr[:500])
    if expected is not None:
        assert p.stdout == expected, (args[:4], len(p.stdout), p.stdout[:120])


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "arrays.lsyn"
    binary = Path(work) / "arrays"
    src.write_text("""function name() -> Text:
    var a = array.fill("hello", 5000)
    val old = a
    a[100] = "world"
    val table = [old, a]
    return table[0][100] + " " + table[1][100]

function sample() -> Int:
    var source = array.fill([1, 2, 3], 5000)
    val before = source
    source[4111][1] = 40
    return source[4111][1] + before[4111][1]

function bounded() -> Int:
    val big = array.fill(42, 4294967295)
    return big[0]

function shared() -> Int:
    val block = array.fill(42, 5000)
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => block[4])
        val second = group.spawn(() => block[4999])
        (group.join(first), group.join(second))
    return a + b

function answer() -> Int:
    var xs = array.fill(12, 65537)
    val ys = xs
    xs[65536] = 30
    assert xs != ys
    assert xs.length() == 65537
    assert xs[65535:] == [12, 30]
    return ys[65536] + xs[65536]

function square() -> Int:
    var rows = array.fill(array.fill(2, 64), 64)
    rows[55][33] = 40
    return rows[55][33] + rows[54][33]

function identity(a: Array[UInt[8], 4096]) -> Array[UInt[8], 4096]:
    return a

@entry
function main():
    assert answer() == 42
    assert name() == "hello world"
    assert sample() == 42
    assert shared() == 84
    assert square() == 42
    val b: Array[UInt[8], 4096] = array.fill(97, 4096)
    val raw = b.to_bytes()
    assert raw.byte_length() == 4096
    match raw.to_array(4096):
        case Some(a):
            assert identity(a) == b
        case None:
            assert false
    match b[:].to_array(4096):
        case Some(a):
            assert a.to_bytes() == raw
        case None:
            assert false
""")
    for mode in ("start", "start-jit"):
        run(mode, src)
    run("build", src, binary, expected=None)
    subprocess.run([binary], check=True, timeout=30)
    for mode in ("run", "jit"):
        run(mode, "--list-elements", "65536", src, "bounded", error="error[E_LIMIT]")
        run(mode, "--list-live-bytes", "4096", src, "answer", error="error[E_LIMIT]")
        run(mode, src, "identity", "Array(1)", error="error[E_ARGUMENT]")

    # A constructor with distinct literals must not expand into thousands
    # of independent native calls and live temporary registers.
    for count, syntax in [(4097, "Array({})"), (65537, "[{}]")]:
        values = syntax.format(", ".join(map(str, range(count))))
        src.write_text(f"function last() -> Int:\n    val a = {values}\n    return a[{count-1}]\n")
        for mode in ("run", "jit"):
            run(mode, src, "last", expected=f"{count-1}\n")

    # Check exact CLI round trips, including elements with variable wire size.
    for elem, item in [("UInt[8]", "37"), ("Int", "-22"), ("Text", '"cat"'),
                       ("List[Int]", "[11]"), ("Array[Int, 2]", "Array(1, 2)")]:
        ty = f"Array[{elem}, 4096]"
        src.write_text(f"function echo(a: {ty}) -> {ty}:\n    return a\n")
        argument = "Array(" + ",".join([item] * 4096) + ")"
        spelling = "Array[Int, 2](1, 2)" if elem.startswith("Array") else item
        expected = ty + "(" + ", ".join([spelling] * 4096) + ")\n"
        for mode in ("run", "jit"):
            run(mode, src, "echo", argument, expected=expected)
