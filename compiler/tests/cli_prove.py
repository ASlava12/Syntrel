"""Contract proofs must cover every order class or the complete finite domain."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
clamp = """function clamp(value: Int, low: Int, high: Int) -> Int:
    requires low <= high
    ensures low <= result and result <= high
    if value < low:
        return low
    if value > high:
        return high
    return value
"""
huge = 10**55 + 7

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "contracts.lsyn"

    def check(code, name, expected, detail=""):
        src.write_text(code)
        p = subprocess.run([cli, "prove", src, name], capture_output=True, text=True,
                           cwd=work, timeout=20)
        if expected == "PROVED":
            assert p.returncode == 0 and not p.stderr and p.stdout.startswith("PROVED:"), (code, p)
        else:
            assert p.returncode == 1 and not p.stdout and f"error[{expected}]" in p.stderr, (code, p)
        assert detail in p.stdout + p.stderr, (code, p)
        assert list(Path(work).iterdir()) == [src]
        assert src.read_text() == code

    check(clamp, "clamp", "PROVED", "18 admitted of 27")
    check(clamp.replace("return low", "return value"), "clamp", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(clamp.replace("if value < low:", "if low > value:"), "clamp", "PROVED")
    check(clamp.replace("requires low <= high", "requires low < low"), "clamp", "E_PROOF_UNKNOWN", "excludes")
    for number in [0, 1, huge, -huge]:
        check(f"""function bad(x: Int) -> Int:
    ensures result != {number}
    return x
""", "bad", "E_COUNTEREXAMPLE", f"({number})")
    check(f"""function interior(x: Int, y: Int) -> Bool:
    requires x > {huge} and y < {huge+3}
    ensures result
    return x >= y
""", "interior", "E_COUNTEREXAMPLE", f"({huge+1}, {huge+2})")
    for kind, boundary in [("Int[8]", -128), ("UInt[8]", 255), ("Int[64]", 2**63-1)]:
        check(f"""function edge(x: {kind}) -> {kind}:
    assert x != {boundary}
    return x
""", "edge", "E_COUNTEREXAMPLE", f"({boundary})")
    check("""function flip(x: Bool) -> Bool:
    ensures result != x
    return not x
""", "flip", "PROVED", "2 admitted of 2")
    inc = """function inc(x: UInt[8]) -> UInt[8]:
    requires x < 255
    ensures result > x
    return x + 1
"""
    check(inc, "inc", "PROVED", "255 admitted of 256")
    check(inc.replace("x < 255", "x <= 255"), "inc", "E_COUNTEREXAMPLE", "(255): E_OVERFLOW")
    check(inc.replace("UInt[8]", "Int"), "inc", "E_PROOF_UNKNOWN")
    check(inc.replace("UInt[8]", "UInt[32]"), "inc", "E_PROOF_UNKNOWN")
    check("""function quotient(x: UInt[8]) -> UInt[8]:
    ensures result <= 8
    return 8 // x
""", "quotient", "E_COUNTEREXAMPLE", "E_DIVIDE_ZERO")
    check("""function plain(x: Int) -> Int:
    return x
""", "plain", "E_PROOF_UNKNOWN", "no ensures")
    check("""function call(x: Int) -> Int:
    ensures result == x
    return helper(x)
function helper(x: Int) -> Int:
    return x
""", "call", "E_PROOF_UNKNOWN")
    check("""function spin(flag: Bool) -> Bool:
    ensures result == flag
    while flag:
        pass
    return flag
""", "spin", "E_PROOF_UNKNOWN")
    check("""function absolute(x: Int) -> Int:
    ensures result >= 0
    ensures result == x or result == -x
    if x < 0:
        return -x
    return x
""", "absolute", "PROVED")
    check("""function opposite(x: Int, y: Int) -> Bool:
    requires x > 0 and y < 0
    ensures result
    return x != -y
""", "opposite", "E_COUNTEREXAMPLE", "(1, -1)")
    # Repeated edits of the same file must invalidate the result without
    # accumulating proof, object or cache files in the user's directory.
    for i in range(12):
        check(f"""function bound(x: Int) -> Int:
    requires x <= {i}
    ensures result <= 5
    return x
""", "bound", "PROVED" if i <= 5 else "E_COUNTEREXAMPLE")
    check("""function side_effect(x: Int) -> Int:
    ensures result == x
    ignore console.write_line("never execute this")
    return x
""", "side_effect", "E_PROOF_UNKNOWN")
    distance = """function distance(a: UInt[8], b: UInt[8]) -> UInt[8]:
    ensures (result == 0) == (a == b)
    if a < b:
        return b - a
    return a - b
"""
    check(distance, "distance", "PROVED", "65536 admitted of 65536")
    check(distance.replace("return b - a", "return a - b"), "distance", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(distance.replace("UInt[8]", "UInt[9]"), "distance", "E_PROOF_UNKNOWN")
