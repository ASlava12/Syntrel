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
    assert "kept array index" in check(packet, "byte_at", (0, 0, 0))
    for mode in ("--both", "--aot"):
        assert "1 passed" in run("test", mode, packet)
    src = Path(work) / "boundaries.lsyn"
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
