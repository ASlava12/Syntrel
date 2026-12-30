"""Exact narrowing after a fixed-width bit mask across Syntrel backends."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
source = """
const MASK = 255 as UInt[64]
function low(x: UInt[64]) -> UInt[8]:
    ensures (result as UInt[64]) == (x & 255)
    val bits = x & 255
    val copy = bits
    return copy as UInt[8]
function left(x: UInt[64]) -> UInt[8]:
    return (255 & x) as UInt[8]
function signed(x: Int[32]) -> UInt[8]:
    return (x & 255) as UInt[8]
function small(x: UInt[64]) -> Int[8]:
    return (x & 127) as Int[8]
function last(x: UInt[64], y: UInt[64]) -> UInt[8]:
    return (x & y & 255) as UInt[8]
function named(x: UInt[64]) -> UInt[8]:
    return (x & MASK) as UInt[8]
function wide(x: UInt[257]) -> UInt[65]:
    return (x & 36893488147419103231) as UInt[65]
@test
function masked():
    assert low(18446744073709551615) == 255
    assert left(1025) == 1
    assert signed(-1) == 255
    assert small(255) == 127
    assert last(1023, 511) == 255
    assert named(257) == 1
    assert wide(73786976294838206463) == 36893488147419103231

function next_word(inout calls: UInt[64]) -> UInt[64]:
    calls += 1
    return 1027

function extract(x: UInt[16]) -> UInt[8]:
    val bits = (x >> 4) & 0xff
    return bits as UInt[8]

function forwarded(x: UInt[64], n: UInt[64]) -> UInt[8]:
    val bits = MASK & x
    var i: UInt[64] = 0
    if n > 1:
        i += 1
    while i < n:
        val copy = bits
        assert (copy as UInt[8]) == low(x)
        i += 1
    return bits as UInt[8]

@test
function edges():
    assert forwarded(511, 0) == 255
    assert forwarded(512, 1) == 0
    assert forwarded(1027, 5) == 3
    var calls: UInt[64] = 0
    assert (255 & next_word(inout calls)) as UInt[8] == 3
    val once = MASK & next_word(inout calls)
    assert once as UInt[8] == 3
    assert calls == 2
    val negative: Int[32] = -1
    val zero = negative & 0
    assert zero as Int[1] == 0
    assert (negative & 0) as UInt[1] == 0
    assert (negative & 1) as UInt[1] == 1
    assert (negative & 127) as Saturating[Int[8]] == 127
    assert (negative & 255) as Wrapping[UInt[8]] == 255
    var i: UInt[16] = 0
    while i < 4096:
        assert (extract(i) as UInt[16]) == (i >> 4)
        i += 1
"""

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "masked.lsyn"
    src.write_text(source)
    for mode in ("--both", "--aot"):
        result = subprocess.check_output([cli, "test", mode, src], timeout=30)
        assert b"2 passed, 0 failed" in result, result[-200:]
    if b"riscv64-none\t" in subprocess.check_output([cli, "targets"]):
        report = subprocess.check_output([cli, "emit-object", src, "extract", Path(work) / "mask.o",
                                          "riscv64-none", "--stack-guard", "--report"])
        assert b"runtime" not in report and b"undefined" not in report, report
    proof = subprocess.check_output([cli, "prove", src, "low"], timeout=10)
    assert b"PROVED" in proof, proof
    src.write_text(source.replace("== (x & 255)", "== (x & 127)"))
    wrong = subprocess.run([cli, "prove", src, "low"], timeout=10, capture_output=True)
    assert wrong.returncode and b"E_COUNTEREXAMPLE" in wrong.stderr, wrong
    for expr, target in [
        ("x & 256", "UInt[8]"), ("128 & x", "Int[8]"),
        ("x & 255", "Saturating[Int[8]]"), ("x & 511", "Wrapping[UInt[8]]"),
        ("x & y", "UInt[8]"), ("x | 255", "UInt[8]"), ("x ^ 255", "UInt[8]"),
        ("(x & 255) + 1", "UInt[8]"), ("(x & 255) | 256", "UInt[8]"),
        ("x & 18446744073709551616", "UInt[64]"), ("x", "UInt[8]"),
    ]:
        src.write_text(f"function bad(x: UInt[257], y: UInt[257]) -> {target}:\n"
                       f"    return ({expr}) as {target}\n")
        p = subprocess.run([cli, "check", src], capture_output=True)
        assert p.returncode and b"E_CONVERSION" in p.stderr, (expr, p)

    for binding in [
        "var bits = x & 255",
        "val bits = x & 255\n    val later: () -> UInt[8] effects [] = () => bits as UInt[8]",
        "val bits = x & 256",
        "val masked = x & 255\n    val bits = x",
        "val masked = x & 255\n    val bits = masked + 1",
        "if x == 0:\n        val bits = x & 255\n    val bits = x",
    ]:
        src.write_text(f"function bad(x: UInt[64]) -> UInt[8]:\n    {binding}\n"
                       "    return bits as UInt[8]\n")
        p = subprocess.run([cli, "check", src], capture_output=True)
        assert p.returncode and b"E_CONVERSION" in p.stderr, (binding, p)
