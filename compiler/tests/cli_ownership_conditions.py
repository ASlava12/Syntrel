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
    assert p.returncode == int(error is not None), (args, p)
    if not error and args[1:2] == ("check",):
        assert p.stdout.startswith("OK:"), (args, p)
    else:
        assert not p.stdout, (args, p)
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
        "match flag and gate(take key):\n        case false:\n            ignore key.value",
        "match flag:\n        case true if gate(take key):\n            return\n        case true:\n            ignore key.value",
        "match flag and (gate(take key) or true):\n        case =flag:\n            ignore key.value",
        "match flag or gate(take key):\n        case true | false:\n            ignore key.value",
        "match flag:\n        case false if gate(take key):\n            return\n    ignore key.value",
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
    src.write_text("""function bad(flag: Bool):
    val result: Result[Int, Bool] = Ok(7)
    match flag or result == Ok(7):
        case true:
            return
        case false:
            ignore result
""")
    run(cli, "check", src, error="E_MUST_USE")

    # Enumerate concrete executions independently of the compiler. A failed
    # guard can leave a moved key only on the matching subject's path.
    for pattern in ("true", "false", "_", "=expected"):
        for operator in ("and", "or"):
            for suffix in ("", " and false", " or true"):
                for target in (False, True):
                    unsafe = False
                    for expected in (False, True):
                        literal = expected if pattern == "=expected" else pattern == "true"
                        matches = pattern == "_" or literal == target
                        for flag in (False, True):
                            for reply in (False, True):
                                called = matches and (flag if operator == "and" else not flag)
                                success = reply if not suffix else suffix == " or true"
                                unsafe |= called and not success
                    src.write_text(header + f"""function trial(subject: Bool, flag: Bool, expected: Bool):
    val key = Key(1)
    match subject:
        case {pattern} if flag {operator} (gate(take key){suffix}):
            return
        case {str(target).lower()}:
            ignore key.value
""")
                    run(cli, "check", src, error="E_MOVE" if unsafe else None)

    # Compare against a literal on either side. Enumerate the actual calls
    # reaching the fallthrough, independent of the checker's state joins.
    for op in ("and", "or"):
        for suffix in ("", " and false", " or true"):
            term = f"(flag {op} (gate(take key){suffix}))"
            for cmp in ("==", "!="):
                for literal in (True, False):
                    word = str(literal).lower()
                    unsafe = False
                    for flag in (True, False):
                        for reply in (True, False):
                            called = flag if op == "and" else not flag
                            value = reply if not suffix else suffix == " or true"
                            result = value if called else flag
                            returns = result == literal if cmp == "==" else result != literal
                            unsafe |= called and not returns
                    for a, b in ((term, word), (word, term)):
                        for use in ("ignore inspect(borrow key)", "update(inout key, true)"):
                            src.write_text(header + f"""function trial(flag: Bool):
    var key = Key(7)
    if {a} {cmp} {b}:
        return
    {use}
""")
                            run(cli, "check", src, error="E_MOVE" if unsafe else None)

    for call in ("see(borrow key", "update(inout key"):
        src.write_text(header + f"""function trial(flag: Bool):
    var key = Key(7)
    {call}, (flag and gate(take key)) == true)
""")
        run(cli, "check", src, error="E_ACCESS")

    src.write_text("""function trial(flag: Bool):
    val result: Result[Int, Bool] = Ok(7)
    if false != (flag or result == Ok(7)):
        return
    ignore result
""")
    run(cli, "check", src, error="E_MUST_USE")

    results = fixture.with_name("result_reachability.lsyn")
    run(cli, "start", results)
    run(cli, "start-jit", results)
    run(cli, "build", "-O2", results, app)
    run(app)
    definitions = results.read_text().split("function writeback(")[0]
    # Enumerate both values of an independent flag. The fallible call can
    # fail whenever the operand actually executes, even inside a match.
    forms = [
        "val left = item(true)\n    ignore left == Ok({expr})",
        "ignore item(false) != Ok({expr})",
        "val xs = [item(true)] + [item({expr})]\n    ignore xs",
        "val xs = [item(true)] + [item(true)] + [item({expr})]\n    ignore xs",
        """match item(true):
        case Ok(_) if {expr}:
            pass
        case Ok(_):
            pass
        case Err(_):
            pass""",
    ]
    for lhs, values in [
        ("false", (False, False)), ("true", (True, True)), ("flag", (False, True)),
        ("(flag and false)", (False, False)), ("(flag or true)", (True, True)),
    ]:
        for op in ("and", "or"):
            reachable = any(v if op == "and" else not v for v in values)
            for form in forms:
                body = form.format(expr=f"{lhs} {op} step(fail)?")
                src.write_text(definitions + f"""function trial(flag: Bool, fail: Bool) -> Result[Unit, Bool]:
    {body}
    return Ok(())
""")
                run(cli, "check", src, error="E_MUST_USE" if reachable else None)

    # Equality handles the old value only. A replacement from the right
    # operand remains pending even when it happens on just one path.
    for rhs in ("replace(inout left)", "flag and replace(inout left)",
                "left == Ok(step(flag)?)", "step(flag)?"):
        src.write_text(definitions + f"""function bad(flag: Bool) -> Result[Unit, Bool]:
    var left = item(true)
    ignore left == Ok({rhs})
    return Ok(())
""")
        run(cli, "check", src, error="E_MUST_USE")

    # An assignment through inout is a fresh obligation even when the
    # value used by the comparison had already been handled.
    src.write_text(definitions + """function bad(flag: Bool) -> Result[Unit, Bool]:
    var left = item(true)
    ignore left
    ignore left == Ok(step(flag)? and replace(inout left))
    return Ok(())
""")
    run(cli, "check", src, error="E_MUST_USE")
