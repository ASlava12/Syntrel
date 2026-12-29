"""Short-circuit ownership and Result obligations on distinct control-flow exits."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixture = Path(__file__).parent / "fixtures" / "ownership_conditions.lsyn"
header = fixture.read_text().split("function check(")[0]


def run(*args, error=None):
    p = subprocess.run(args, text=True, capture_output=True, timeout=30)
    assert p.returncode == int(error is not None) and not p.stdout, (args, p)
    assert (f"error[{error}]" in p.stderr if error else not p.stderr), (args, p)


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "app"
    run(cli, "start", fixture)
    run(cli, "start-jit", fixture)
    run(cli, "build", "-O2", fixture, app)
    run(app)
    src = Path(work) / "bad.lsyn"
    for body in [
        "ignore flag and gate(take key) and false\n    ignore key.value",
        "ignore gate(take key) or true\n    ignore key.value",
        "if flag and gate(take key):\n        return\n    ignore key.value",
        "if flag or gate(take key):\n        ignore key.value",
        "while flag and gate(take key):\n        continue",
        "while flag or gate(take key):\n        break\n    ignore key.value",
        "val x = if flag and gate(take key):\n        0\n    else:\n        key.value",
        "match flag:\n        case _ if gate(take key):\n            return\n        case _:\n            ignore key.value",
    ]:
        src.write_text(header + "function bad(flag: Bool):\n    val key = Key(1)\n    " + body + "\n")
        run(cli, "check", src, error="E_MOVE")
    src.write_text("""function bad(flag: Bool):
    val result: Result[Int, Bool] = Ok(7)
    if flag or result == Ok(7):
        return
    ignore result
""")
    run(cli, "check", src, error="E_MUST_USE")
    # A refutable pattern may skip the entire guard.
    src.write_text("""function bad(flag: Bool):
    val result: Result[Int, Bool] = Ok(7)
    match flag:
        case true if result == Ok(7):
            return
        case _:
            return
""")
    run(cli, "check", src, error="E_MUST_USE")
