"""Cross-check proof verdicts against every input and an independent Python oracle."""
import ast
from itertools import product
import operator
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, error=None):
    p = subprocess.run(args, capture_output=True, timeout=40)
    if error:
        assert p.returncode == 1 and error in p.stderr and not p.stdout, (args, p)
        return p.stderr
    assert p.returncode == 0 and not p.stderr, (args, p)
    return p.stdout


definitions = ["from std import iter"]
driver = ["@entry", "function main() -> Result[ExitStatus, ConsoleError]:"]
checks = {}
mutations = []
expected = bytearray()
inputs = []


def emit(name, low, high, oracle, call, signed=False):
    typ = "Int[8]" if signed else "UInt[8]"
    driver.extend([f"    for j in range({low}, {high}):",
                   f"        val x = j.try_as::[{typ}]().ok().value_or(0)",
                   f"        console.write_bytes({call})?"])
    for x in range(low, high):
        inputs.append((name, x))
        expected.append(oracle(x) & 255)


# All splits of one byte. Recover the arguments with division and remainder
# in the driver, independently of the generated shifts and masks.
for k in range(1, 8):
    header = f"Header{k}"
    name = f"pack{k}"
    hi, lo = f"UInt[{8-k}]", f"UInt[{k}]"
    definitions.append(f"""@derive(BinaryHeader)
struct {header}:
    a: {hi}
    b: {lo}

function {name}(a: {hi}, b: {lo}) -> Bytes:
    ensures result.byte_length() == 1
    ensures read_{header}(result) == Some(({header}(a, b), 1))
    ensures result[0] == (((a as UInt[8]) << {k}) | (b as UInt[8]))
    return encode_{header}({header}(a, b)).value_or(b"")""")
    broken = definitions[-1].replace(f"encode_{header}({header}(a, b))",
                                     f"encode_{header}({header}(a, 0))")
    failures = {(a, b) for a in range(1 << (8-k)) for b in range(1, 1 << k)}
    mutations.append((name, broken, failures, b"E_POSTCONDITION"))
    checks[header] = b"BinaryHeader"
    checks[name] = b"sequence bounds and MIR contracts"
    emit(name, 0, 256, lambda x: x,
         f"{name}((x // {1 << k}).try_as::[{hi}]().ok().value_or(0), "
         f"(x % {1 << k}).try_as::[{lo}]().ok().value_or(0))")

# Include both success boundaries, the negative rejected branch, and the
# positive rejected branch. Observe signed outputs in two's complement.
for signed in (False, True):
    for bits in range(2, 8):
        typ = f"{'Int' if signed else 'UInt'}[{bits}]"
        name = f"cut_{'s' if signed else 'u'}{bits}"
        lo = -(1 << (bits - 1)) if signed else 0
        hi = (1 << (bits - signed)) - 1
        definitions.append(f"""function {name}(x: Int[8]) -> {typ}:
    val n = x.try_as::[{typ}]().ok().value_or(1)
    if x < {lo}:
        assert n == 1
    elif x > {hi}:
        assert n == 1
    else:
        assert (n as Int[8]) == x
    return n""")
        broken = definitions[-1].replace(f"if x < {lo}:", f"if x < {lo-1}:")
        mutations.append((name, broken, {(lo-1,)}, b"E_ASSERT"))
        checks[name] = b"constructed values"
        emit(name, -128, 128, lambda x: x if lo <= x <= hi else 1,
             f"{name}(x).to_be_bytes()", signed=True)

# Only the first range is symbolically certified. The second needs
# exhaustive checking because of its two noncontiguous masks.
definitions.append("""function direct(x: UInt[8]) -> Bytes:
    ensures iter.all(range(1), i => result[i] == x)
    return x.to_be_bytes()

function masked(x: UInt[8]) -> Bytes:
    ensures iter.all(range(1), i => result[i] == x)
    return ((x & 85) | (x & 170)).to_be_bytes()""")
checks["direct"] = b"sequence bounds and MIR contracts"
checks["masked"] = b"exhaustive, 256 admitted of 256"
for name in ("direct", "masked"):
    emit(name, 0, 256, lambda x: x, f"{name}(x)")
driver.append("    return Ok(ExitStatus(0))")


def compare(*args):
    data = run(*args)
    assert len(data) == len(expected), (args, len(data), len(expected))
    for case, got, want in zip(inputs, data, expected):
        assert got == want, (args, case, got, want)


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "main.lsyn"
    app = Path(work) / "app"
    src.write_text("\n\n".join(definitions) + "\n\n" + "\n".join(driver) + "\n")
    for name, method in checks.items():
        verdict = run(cli, "prove", src, name)
        assert verdict.startswith(b"PROVED:") and method in verdict, (name, verdict)
    compare(cli, "start", src)
    compare(cli, "start-jit", src)
    for level in ("-O0", "-O2"):
        run(cli, "build", level, src, app)
        compare(app)
        report = run(cli, "build", level, "--elide-proven", src, app)
        assert report.strip() == b"Proven range postconditions removed: 1", report
        compare(app)

    # Narrow the accepted range incorrectly or drop the low field.
    # An arbitrary diagnostic is insufficient: the witness itself must fail.
    for name, code, violations, error in mutations:
        src.write_text(code)
        report = run(cli, "prove", src, name, error=b"E_COUNTEREXAMPLE")
        match = re.search(rb"counterexample \(([-0-9, ]+)\): " + error, report)
        assert match and tuple(map(int, match[1].split(b","))) in violations, (name, report)

    # The cardinality limit applies to the whole product, before filtering.
    pair = """function choose(x: UInt[8], y: UInt[8]) -> Bytes:
    requires x <= y
    ensures result[0] == x
    return ((x & 85) | (x & 170)).to_be_bytes()
"""
    src.write_text(pair)
    admitted = sum(x <= y for x in range(256) for y in range(256))
    report = run(cli, "prove", src, "choose")
    assert f"exhaustive, {admitted} admitted of 65536".encode() in report, report
    src.write_text(pair.replace("y: UInt[8]", "y: UInt[9]").replace("x <= y", "(x as UInt[9]) <= y"))
    run(cli, "prove", src, "choose", error=b"E_PROOF_UNKNOWN")
    for extra in ("body: Bytes", "cells: Array[UInt[8], 1]", "n: Int", "z: UInt[128]"):
        src.write_text(pair.replace("y: UInt[8]", extra).replace("x <= y", "x < 128"))
        run(cli, "prove", src, "choose", error=b"E_PROOF_UNKNOWN")
    src.write_text(pair.replace("x: UInt[8], y: UInt[8]", "x: UInt[8]").replace("x <= y", "x < 0"))
    run(cli, "prove", src, "choose", error=b"E_PROOF_UNKNOWN")

    src.write_text("""function masked(x: UInt[4], flip: Bool) -> Bytes:
    ensures result.byte_length() == 1
    val y = (x & 5) | (x & 10)
    if flip:
        return (~y).to_be_bytes()
    return y.to_be_bytes()
""")
    assert b"32 admitted of 32" in run(cli, "prove", src, "masked")
    src.write_text("""function neg(x: Int[8]) -> Bytes:
    requires x < 0
    ensures result[0] != 201
    return x.to_be_bytes()
""")
    failure = run(cli, "prove", src, "neg", error=b"E_COUNTEREXAMPLE")
    assert b"(-55): E_POSTCONDITION" in failure, failure
    src.write_text("""function stalled(x: UInt[8]) -> Bytes:
    ensures result[0] == x
    while x == 148:
        pass
    return x.to_be_bytes()
""")
    assert b"E_LIMIT" in run(cli, "prove", src, "stalled", error=b"E_PROOF_UNKNOWN")

    # A failed requirement of a helper must not silently filter out a case.
    src.write_text("""function guard(x: UInt[8]) -> UInt[8]:
    requires x != 148
    return x

function caller(x: UInt[8]) -> Bytes:
    ensures result[0] == x
    val y = guard(x)
    return ((y & 85) | (y & 170)).to_be_bytes()
""")
    failure = run(cli, "prove", src, "caller", error=b"E_COUNTEREXAMPLE")
    assert b"(148): E_PRECONDITION" in failure, failure

    # Replay a rejected input in every engine. The rotation has
    # precisely one witness, away from the bounds and the source literals.
    for name, code, violates in [
        ("half", """function half(x: UInt[8]) -> UInt[7]:
    ensures result != 73
    return (x >> 1).try_as::[UInt[7]]().ok().value_or(0)
""", lambda x: x // 2 == 73),
        ("rotate", """from std import iter

function rotate(x: UInt[8]) -> Bytes:
    ensures iter.all(range(1), i => result[i] != 73)
    return (((x & 15) << 4) | (x >> 4)).to_be_bytes()
""", lambda x: (x % 16) * 16 + x // 16 == 73),
    ]:
        witness = next(x for x in range(256) if violates(x))
        src.write_text(code + f"""
@entry
function main():
    val output = {name}({witness})
""")
        failure = run(cli, "prove", src, name, error=b"E_COUNTEREXAMPLE")
        assert f"({witness}): E_POSTCONDITION".encode() in failure, failure
        for mode in ("start", "start-jit"):
            run(cli, mode, src, error=b"E_POSTCONDITION")
        for level in ("-O0", "-O2"):
            report = run(cli, "build", level, "--elide-proven", src, app)
            assert report.strip() == b"Proven range postconditions removed: 0", report
            run(app, error=b"E_POSTCONDITION")

    # Compare signed words against the high or low byte. Equal outcomes
    # require both implications, even for adjacent strict/weak thresholds.
    orders = {"<": operator.lt, "<=": operator.le, ">": operator.gt, ">=": operator.ge}
    for left, right, threshold, pos, relation in product(orders, orders, range(126, 130), (0, 1), ("==", "!=")):
        src.write_text(f"""function compare(raw: Bytes) -> Bytes:
    requires raw.byte_length() == 2
    val x = raw.read_be::[Int[16]]().value_or(0)
    assert (x {left} 0) {relation} (raw[{pos}] {right} {threshold})
    return raw
""")

        def accepted(data):
            x = int.from_bytes(data, "big", signed=True)
            return (orders[left](x, 0) == orders[right](data[pos], threshold)) == (relation == "==")

        if all(accepted(n.to_bytes(2, "big")) for n in range(65536)):
            assert b"PROVED:" in run(cli, "prove", src, "compare")
        else:
            failure = run(cli, "prove", src, "compare", error=b"E_COUNTEREXAMPLE")
            match = re.search(rb"counterexample \((b\".*?\")\): E_ASSERT", failure)
            assert match, failure
            data = ast.literal_eval(match[1].decode("ascii"))
            assert len(data) == 2 and not accepted(data), failure
