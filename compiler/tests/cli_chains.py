"""Left folds preserve evaluation, context, operator sites and cache identity."""
from pathlib import Path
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
    src = Path(work) / "fold.lang"
    binary = Path(work) / "fold"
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
    assert "a" + "b" + "c" == "abc"
    assert [1] + [2] + [3] == [1, 2, 3]
    assert (8, 9)[1 + 1 - 1] == 9
    return ExitStatus(0)
""")
    for mode in ("start", "start-jit"):
        run(mode, src, output="")
    run("build", src, binary)
    subprocess.run([binary], check=True, timeout=20)

    for typ, expression, answer in [
        ("Int", "0" + " - 1" * 10000, "-10000"),
        ("Bool", "true" + " and true" * 10000, "true"),
        ("Bool", "false" + " or false" * 10000, "false"),
    ]:
        src.write_text(f"function answer() -> {typ}:\n    return {expression}\n")
        run("run", src, "answer", output=answer+"\n", small=True)

    # The optional live-byte budget fits a batch of partial strings, but
    # cannot hold every prefix of the 1,025-byte result simultaneously.
    src.write_text("function join(x: Text) -> Text:\n    return x" + " + x" * 1024 + "\n")
    for mode in ("run", "jit"):
        run(mode, "--blob-live-bytes", "200000", src, "join", "a", output='"' + "a" * 1025 + '"\n')

    for flags in ([], ["--jit"]):
        run("repl", *flags, stdin="1000" + " - 1" * 500 + "\n:quit\n", output="500\n")

    prefix = "function answer() -> Int:\n    return 1" + " + 1" * 500
    src.write_text(prefix + " - true\n")
    assert ":2:2016" in run("check", src, error="error[E_TYPE]").stderr
    src.write_text("function answer() -> UInt[8]:\n    val x: UInt[8] = 249\n    return x + 1 + 6 - 1\n")
    for mode in ("run", "jit"):
        assert ":3:18" in run(mode, src, "answer", error="E_OVERFLOW").stderr
