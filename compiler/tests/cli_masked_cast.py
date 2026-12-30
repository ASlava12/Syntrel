"""Exact narrowing after fixed-width masks, shifts and packed fields across Syntrel backends."""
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

function high(x: UInt[64]) -> UInt[8]:
    ensures (result as UInt[64]) == (x >> 56)
    val part = x >> 56
    return part as UInt[8]
function signed_high(x: Int[64]) -> Int[8]:
    ensures (result as Int[64]) == (x >> 56)
    val part = x >> 56
    var i: UInt[8] = 0
    while i < 2:
        i += 1
    return part as Int[8]
function wide_high(x: UInt[257]) -> UInt[1]:
    return (x >> 256) as UInt[1]
function chain_high(x: UInt[16]) -> Int[8]:
    return (x >> 1 >> 9) as Int[8]
function huge_count(x: Int[16]) -> Int[1]:
    return (x >> 18446744073709551616) as Int[1]
@test
function shifts():
    assert high(18446744073709551615) == 255
    assert high(72057594037927935) == 0
    assert signed_high(-9223372036854775808) == -128
    assert signed_high(9223372036854775807) == 127
    assert signed_high(-1) == -1
    assert wide_high(1 << 256) == 1
    assert chain_high(65535) == 63
    assert huge_count(-1) == -1
    assert huge_count(1) == 0
    val word: UInt[16] = 65535
    assert (word >> 16) as Int[1] == 0
    assert (word >> 15) as UInt[1] == 1
    assert (word >> 8) as Wrapping[UInt[8]] == 255

function packed(hi: UInt[8], lo: UInt[8]) -> UInt[11]:
    ensures (result as UInt[64]) == ((((hi & 7) as UInt[64]) << 8) | (lo as UInt[64]))
    val top = ((hi & 7) as UInt[64]) << 8
    val part = top | (lo as UInt[64])
    return part as UInt[11]

function assemble(a: UInt[8], b: UInt[8], c: UInt[8]) -> UInt[20]:
    val first = ((a & 15) as UInt[32]) << 16
    var i: UInt[8] = 0
    while i < 2:
        i += 1
    val middle = (b as UInt[32]) << 8
    return (first | middle | (c as UInt[32])) as UInt[20]

@test
function packing():
    assert packed(255, 255) == 2047
    assert packed(8, 1) == 1
    assert assemble(255, 255, 255) == 1048575
    assert assemble(1, 2, 3) == 66051
    val hi: UInt[257] = 15
    assert (((hi & 15) << 192) | 3) as UInt[196] == ((15 << 192) | 3)
    assert (((hi & 15) << 2 << 2) | 1) as UInt[8] == 241
    assert (((hi & 7) << 4) | 15) as Int[8] == 127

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

# Every 8-bit pattern, including sign extension and counts past the width.
for kind, first, last in (("Int", -128, 127), ("UInt", 0, 255)):
    source += f"""
@test
function all_{kind}():
    var x: {kind}[8] = {first}
    while true:
"""
    for n in range(1, 11):
        narrow = f"{kind}[{max(1, 8 - n)}]"
        source += f"        assert (((x >> {n}) as {narrow}) as {kind}[8]) == (x >> {n})\n"
    source += f"""        if x == {last}:
            break
        x += 1
"""

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "masked.lsyn"
    src.write_text(source)
    for mode in ("--both", "--aot"):
        result = subprocess.check_output([cli, "test", mode, src], timeout=30)
        assert b"6 passed, 0 failed" in result, result[-200:]
    if b"riscv64-none\t" in subprocess.check_output([cli, "targets"]):
        for name in ("extract", "high", "packed"):
            report = subprocess.check_output([cli, "emit-object", src, name, Path(work) / f"{name}.o",
                                              "riscv64-none", "--stack-guard", "--report"])
            assert b"runtime" not in report and b"undefined" not in report, report
    for name in ("low", "high", "packed"):
        proof = subprocess.check_output([cli, "prove", src, name], timeout=10)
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

    for expression, target in [
        ("((x & 15) << 5) | 1", "UInt[8]"), ("((x & 15) << 4) | 256", "UInt[8]"),
        ("((x & 15) << 4) | 1", "Int[8]"), ("(x & 7) << n", "UInt[8]"),
        ("(x & 255) | x", "UInt[8]"), ("(x & 7) << 18446744073709551616", "UInt[8]"),
        ("x >> 55", "UInt[8]"), ("x >> 56", "Int[8]"),
        ("s >> 56", "UInt[8]"), ("s >> 55", "Int[8]"),
        ("s >> 64", "UInt[1]"), ("x >> n", "UInt[8]"),
        ("x >> 0", "UInt[8]"), ("x << 56", "UInt[8]"),
        ("(x >> 56) + 1", "UInt[8]"), ("x >> 1 >> 54", "UInt[8]"),
    ]:
        src.write_text(f"function bad(x: UInt[64], s: Int[64], n: UInt[8]) -> {target}:\n"
                       f"    val part = {expression}\n    return part as {target}\n")
        p = subprocess.run([cli, "check", src], capture_output=True)
        assert p.returncode and b"E_CONVERSION" in p.stderr, (expression, p)
