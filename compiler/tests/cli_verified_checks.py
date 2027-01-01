"""Cross-check verified guard explanations, actual lowering and observable failures."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
packet = Path(__file__).resolve().parents[2] / "examples/protocol/packet_checks.lsyn"


def run(*args, error=None):
    p = subprocess.run([cli, *args], text=True, capture_output=True, timeout=30)
    if error:
        assert p.returncode and f"error[{error}]" in p.stderr, (args, p)
        return p.stderr
    assert p.returncode == 0, (args, p)
    return p.stdout


def check(file, name, counts):
    text = run("prove", "--checks", file, name)
    obj = run("emit-object", file, name, Path(work) / "packet.o", "--report")
    fields = dict(line.split("\t") for line in obj.splitlines())
    actual = tuple(int(fields.get(kind + "_checks_elided", 0)) for kind in ("array", "arithmetic", "shift"))
    assert actual == counts and text.count(" removed ") == sum(counts), (text, obj, counts)
    return text


with tempfile.TemporaryDirectory() as work:
    report = check(packet, "field", (2, 4, 1))
    assert "upper 15 < 16" in report and f"requires at {packet}:4:5" in report, report
    assert "65535, 48" in report and f"requires at {packet}:5:5" in report, report
    guarded = check(packet, "read_field", (2, 3, 1))
    assert "upper 15 < 16" in guarded and f"branch at {packet}:34:" in guarded, guarded
    assert "kept array index" in check(packet, "byte_at", (0, 0, 0))
    for mode in ("--both", "--aot"):
        assert "1 passed" in run("test", mode, packet)
    src = Path(work) / "boundaries.lsyn"
    src.write_text(packet.read_text().replace("slot >= 8", "slot > 8"))
    weakened = check(src, "read_field", (0, 3, 1))
    assert weakened.count("kept array index") == 2, weakened
    for mode in ("--both", "--aot"):
        run("test", mode, src, error="E_INDEX")
    src.write_text("""function at(n: UInt[64]) -> UInt[8]:
    requires n <= 8
    val data = array.fill(12 as UInt[8], 16)
    return data[n * 2 + 1]

function add(n: UInt[64]) -> UInt[64]:
    requires n <= 18446744073709551614
    return n + 2

function mul(n: UInt[64]) -> UInt[64]:
    requires n <= 9223372036854775808
    return n * 2

function left(n: UInt[64], bits: UInt[64]) -> UInt[64]:
    requires n <= 255
    requires bits <= 57
    return n << bits

function right(n: UInt[64], bits: UInt[64]) -> UInt[64]:
    requires 64 > bits
    return n >> bits

function large(n: UInt[64], bits: UInt[64]) -> UInt[64]:
    requires bits <= 64
    return n >> bits

function signed(n: UInt[64], bits: Int[32]) -> UInt[64]:
    requires bits < 64
    return n >> bits

function join(n: UInt[64], other: UInt[64], select: Bool) -> UInt[64]:
    requires n < 8
    var i = n
    if select:
        i = other
    return i + 1

function wide(n: UInt[64]) -> UInt[64]:
    requires n < 9223372036854775808
    return n * 2 + 1
""")
    assert "upper 17 >= 16" in check(src, "at", (0, 2, 0))
    for name in ("add", "mul", "left", "large", "signed", "join"):
        assert " kept " in check(src, name, (0, 0, 0))
    check(src, "wide", (0, 2, 0))
    check(src, "right", (0, 0, 1))
    for mode in ("run", "jit"):
        for name, args, code in [
            ("at", ["8"], "E_INDEX"),
            ("at", ["9"], "E_PRECONDITION"),
            ("add", [str(2**64-2)], "E_OVERFLOW"),
            ("mul", [str(2**63)], "E_OVERFLOW"),
            ("left", ["255", "57"], "E_OVERFLOW"),
            ("right", ["1", "64"], "E_PRECONDITION"),
            ("signed", ["1", "-1"], "E_SHIFT"),
            ("join", ["1", str(2**64-1), "true"], "E_OVERFLOW"),
            ("wide", [str(2**63)], "E_PRECONDITION"),
        ]:
            run(mode, src, name, *args, error=code)
        assert run(mode, src, "wide", str(2**63-1)).strip() == str(2**64-1)
        assert run(mode, src, "right", str(2**64-1), "63").strip() == "1"
        assert run(mode, src, "large", "1", "64").strip() == "0"
    for arg in ("--model", "--session", "--checks"):
        run("prove", "--checks", arg, src, "wide", error="E_ARGUMENT")
    # Native execution must still fail at the original operation, including
    # a failed precondition which justified removal of a later guard.
    with src.open("a") as out:
        out.write("""
@test
function bad_index():
    assert at(8) == 0

@test
function bad_product():
    assert mul(9223372036854775808) == 0

@test
function bad_contract():
    assert wide(9223372036854775808) == 1

@test
function bad_count():
    assert signed(1, -1) == 0

@test
function bad_shift():
    assert left(255, 57) == 0
""")
    for mode in ("--both", "--aot"):
        errors = run("test", mode, src, error="E_INDEX")
        for test, code in [("bad_index", "E_INDEX"), ("bad_product", "E_OVERFLOW"),
                           ("bad_contract", "E_PRECONDITION"), ("bad_count", "E_SHIFT"),
                           ("bad_shift", "E_OVERFLOW")]:
            assert f" {test}\nerror[{code}]" in errors, errors

    # Independent unbounded arithmetic on both sides of each 64-bit cutoff.
    # Check every decision in the report against the object generator too.
    maximum = 2**64 - 1
    definitions = []
    expected = []
    for op, amount, safe in [
        ("+", 1, maximum-1), ("+", 2**63, 2**63-1),
        ("*", 3, maximum//3), ("*", 2**32, 2**32-1),
        ("<<", 1, maximum >> 1), ("<<", 48, maximum >> 48), ("<<", 63, 1),
    ]:
        for cap in (safe-1, safe, safe+1):
            name = f"edge{len(expected)}"
            operand = f"({amount} as UInt[64])" if op == "<<" else str(amount)
            definitions.append(f"""function {name}(n: UInt[64]) -> UInt[64]:
    requires {cap} >= n
    return n {op} {operand}
""")
            result = {"+": lambda: cap+amount, "*": lambda: cap*amount,
                      "<<": lambda: cap << amount}[op]()
            expected.append((name, op, cap, result))
    src.write_text("\n".join(definitions))
    for name, op, cap, result in expected:
        safe = result <= maximum
        check(src, name, (0, int(safe and op != "<<"), int(safe and op == "<<")))
        if safe:
            assert run("jit", src, name, str(cap)).strip() == str(result)
        else:
            run("jit", src, name, str(cap), error="E_OVERFLOW")


    # Branch facts must survive forwarding, but not an unbounded alternative.
    src.write_text("""function bounded(n: UInt[8], limit: UInt[8]) -> UInt[8]:
    requires limit <= 64
    if n < limit:
        return n * 4
    return 0

function merged(n: UInt[8], other: UInt[8], select: Bool) -> UInt[8]:
    requires n < 128
    requires other < 100
    var i = n
    if select:
        i = other
    return i * 2

function mixed(n: UInt[8], other: UInt[8], select: Bool) -> UInt[8]:
    requires n < 128
    var i = n
    if select:
        i = other
    return i * 2

function walk(n: UInt[8]) -> UInt[8]:
    var i: UInt[8] = 0
    while i < n:
        i += 1
    return i

function past_end(n: UInt[8]) -> UInt[8]:
    var i: UInt[8] = 0
    while i <= n:
        i += 1
    return i

@test
function ends():
    assert bounded(63, 64) == 252
    assert bounded(64, 64) == 0
    assert merged(127, 99, false) == 254
    assert merged(127, 99, true) == 198
    assert walk(255) == 255

@test
function bad_merge():
    assert mixed(0, 128, true) == 0

@test
function bad_loop():
    assert past_end(255) == 0
""")
    text = check(src, "bounded", (0, 1, 0))
    assert "requires at" in text and "branch at" in text and "63, 4" in text, text
    assert check(src, "merged", (0, 1, 0)).count("requires at") == 2
    assert "kept multiplication" in check(src, "mixed", (0, 0, 0))
    assert "254, 1" in check(src, "walk", (0, 1, 0))
    assert "255, 1" in check(src, "past_end", (0, 0, 0))
    for mode in ("--both", "--aot"):
        errors = run("test", mode, src, error="E_OVERFLOW")
        assert errors.count("error[E_OVERFLOW]") == 2 and " ends" not in errors, errors
        assert " bad_merge" in errors and " bad_loop" in errors, errors

    # Non-byte widths use their actual LLVM bit width, including i1 and i63.
    for width in (1, 3, 7, 8, 16, 24, 31, 32, 63, 64):
        top = 2**width - 1
        src.write_text(f"""function shl(n: UInt[{width}], k: UInt[8]) -> UInt[{width}]:
    requires n <= 1
    if k < {width}:
        return n << k
    return 0

function shr(n: UInt[{width}], k: UInt[8]) -> UInt[{width}]:
    if k <= {width}:
        return n >> k
    return n

function plus(n: UInt[{width}]) -> UInt[{width}]:
    if n < {top}:
        return n + 1
    return n
""")
        check(src, "shl", (0, 0, 1))
        assert f"count not proven below {width}" in check(src, "shr", (0, 0, 0))
        check(src, "plus", (0, 1, 0))
        assert run("jit", src, "shl", "1", str(width-1)).strip() == str(2**(width-1))
        assert run("jit", src, "shl", "1", str(width)).strip() == "0"
        assert run("jit", src, "shr", str(top), str(width)).strip() == "0"
        assert run("jit", src, "plus", str(top-1)).strip() == str(top)
