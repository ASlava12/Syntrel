"""Short-circuit ownership and Result obligations on distinct control-flow exits."""
from itertools import product
import random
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
    return p.stderr


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "app"
    run(cli, "start", fixture)
    run(cli, "start-jit", fixture)
    run(cli, "build", "-O2", fixture, app)
    run(app)
    src = Path(work) / "bad.lsyn"
    transfer = fixture.with_name("ownership_transfer.lsyn")
    run(cli, "start", transfer)
    run(cli, "start-jit", transfer)
    run(cli, "build", "-O2", transfer, app)
    run(app)
    # Omit callers so an argument-mode mismatch cannot mask an invalid move.
    functions = transfer.read_text().split("val token =")[0]
    for mode in ("borrow", "inout"):
        for name in ("token", "pending", "outcome"):
            src.write_text(functions.replace(f"take {name}:", f"{mode} {name}:"))
            err = run(cli, "check", src, error="E_MOVE")
            assert f"cannot take '{name}' because the caller owns this '{mode}' parameter" in err, err
            assert "loan declared here" in err and f"{mode} {name}:" in err, err
            assert "use 'take' at the declaration and call site" in err, err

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

    # Enumerate concrete Boolean valuations independently. A write to flag
    # must invalidate its relationship to the first branch, but not other's.
    flags = ("flag", "not flag", "other", "not other")
    changes = ("pass", "flag = not flag", "flag = replacement", "set_flag(inout flag, replacement)")
    helpers = fixture.read_text().split("function repeated(")[0]
    flip = helpers[helpers.index("function flip("):]
    for first, second, change in product(flags, flags, changes):
        overlaps = missing = False
        for flag, other, replacement in product((False, True), repeat=3):
            before = (flag, not flag, other, not other)
            current = {"pass": flag, "flag = not flag": not flag}.get(change, replacement)
            after = (current, not current, other, not other)
            a, b = before[flags.index(first)], after[flags.index(second)]
            overlaps |= a and b
            missing |= not (a or b)
        for init, use, read, error in [
            ("Key(7)", "gate(take value)", "value.value", "E_MOVE" if overlaps else None),
            ("item(true)", "value", "value", "E_MUST_USE" if missing else None),
        ]:
            src.write_text(header + flip + definitions + f"""function trial(input: Bool, other: Bool, replacement: Bool):
    var flag = input
    val value = {init}
    if {first}:
        ignore {use}
    {change}
    if {second}:
        ignore {read}
""")
            run(cli, "check", src, error=error)

    for body in [
        "if flag:\n        ignore gate(take key)\n    flag |> inout flip\n    if not flag:\n        ignore key.value",
        "defer:\n        if not flag:\n            ignore key.value\n    if flag:\n        ignore gate(take key)\n    flip(inout flag)",
        "if flag:\n        ignore gate(take key)\n    while other:\n        flag = not flag\n        break\n    if not flag:\n        ignore key.value",
        "while flag:\n        ignore gate(take key)\n        flag = not flag\n    if not flag:\n        ignore key.value",
        "if flag:\n        ignore gate(take key)\n        flip(inout flag)\n    if not flag:\n        ignore key.value",
        "while flag:\n        ignore gate(take key)\n        flag = false\n    if not flag:\n        ignore key.value",
        "if flag:\n        ignore gate(take key)\n    if other:\n        flag = false\n    if not flag:\n        ignore key.value",
        "if flag:\n        ignore gate(take key)\n    if other:\n        ignore key.value",
        "if flag:\n        ignore gate(take key)\n    if not flag:\n        ignore gate(take key)\n    if flag:\n        ignore key.value",
    ]:
        src.write_text(header + flip + """function bad(input: Bool, other: Bool):
    var flag = input
    val key = Key(7)
    """ + body + "\n")
        run(cli, "check", src, error="E_MOVE")

    # The first seven valuations succeed. Check the last one and keep
    # parameters outside the split budget unconstrained.
    for guard in ("a and b and c", "a and b and c and d"):
        src.write_text(header + f"""function bad(a: Bool, b: Bool, c: Bool, d: Bool):
    val key = Key(7)
    if {guard}:
        ignore gate(take key)
    if a and b and c and d:
        ignore key.value
""")
        run(cli, "check", src, error="E_MOVE")

    # Every unknown write is a fresh choice, even to the same binding.
    # A fourth choice must remain unknown after all three bits are spent.
    for width in (3, 4):
        inputs = ", ".join(f"x{i}: Int" for i in range(width))
        for bits in product((False, True), repeat=width):
            statements = []
            terms = []
            for i, bit in enumerate(bits):
                statements += [f"write_bit(inout flag, x{i})", f"val seen{i} = flag"]
                terms.append(("" if bit else "not ") + f"seen{i}")
            statements += ["if " + " and ".join(terms) + ":",
                           "    ignore gate(take key)", "ignore key.value"]
            src.write_text(header + f"""function write_bit(inout flag: Bool, x: Int):
    flag = x == 1

function bad({inputs}):
    var flag = false
    val key = Key(7)
    """ + "\n    ".join(statements) + "\n")
            run(cli, "check", src, error="E_MOVE")

    # Short paths spend fewer bits. Only the longest path can fail,
    # including when the last write executes inside a deferred cleanup.
    for final in ["""ignore gate(take key)
            write_bit(inout flag, z)
            if flag:
                ignore key.value""", """defer:
                flip(inout flag)
                if flag:
                    ignore key.value
            ignore gate(take key)"""]:
        src.write_text(header + flip + f"""function write_bit(inout flag: Bool, x: Int):
    flag = x == 1

function bad(x: Int, y: Int, z: Int):
    var flag = false
    val key = Key(7)
    write_bit(inout flag, x)
    if flag:
        write_bit(inout flag, y)
        if not flag:
            {final}
""")
        run(cli, "check", src, error="E_MOVE")

    # A guard and loop body can each execute again with a different value.
    for loop in ["""while again(inout flag):
        key = Key(7)
        if flag:
            ignore gate(take key)
    if not flag:
        ignore key.value""", """for step in [true, false]:
        flip(inout flag)
        if flag:
            key = Key(7)
            ignore gate(take key)
        if not flag:
            ignore key.value""", """while true:
        flip(inout flag)
        if not flag:
            break
        key = Key(7)
        ignore gate(take key)
        continue
    ignore key.value"""]:
        src.write_text(header + flip + """function again(inout flag: Bool) -> Bool:
    flip(inout flag)
    return flag

function bad():
    var flag = false
    var key = Key(7)
    """ + loop + "\n")
        run(cli, "check", src, error="E_MOVE")

    # The loop binder is unknown even on replay. Compute hazards from
    # actual values, independently of the compiler's equality tracking.
    changes = [
        ("pass", lambda a, c: (a, a)),
        ("b = a", lambda a, c: (a, a)),
        ("a = not a", lambda a, c: (not a, a)),
        ("b = not b", lambda a, c: (a, not a)),
        ("flip(inout a)", lambda a, c: (not a, a)),
        ("flip(inout b)", lambda a, c: (a, not a)),
        ("b = choice", lambda a, c: (a, c)),
        ("if choice:\n            a = not a", lambda a, c: (a != c, a)),
        ("if a:\n            b = false", lambda a, c: (a, False)),
        ("if not a:\n            b = true", lambda a, c: (a, True)),
    ]
    for setup in ["var b = a", "var b = true\n        if not a:\n            b = false"]:
        for change, evaluate in changes:
            pairs = {evaluate(bit, c) for bit, c in product((False, True), repeat=2)}
            for code, hazard, check in [
                ("E_MOVE", (True, False), """val key = Key(7)
        if a:
            ignore gate(take key)
        if not b:
            ignore key.value"""),
                ("E_MUST_USE", (False, True), """val r = item(true)
        if a:
            ignore r
        if b:
            ignore step(true)?
        ignore r"""),
            ]:
                src.write_text(header + flip + definitions + f"""function trial(x: Bool, y: Bool, choice: Bool) -> Result[Unit, Bool]:
    for bit in [x, y]:
        var a = bit
        {setup}
        {change}
        {check}
    return Ok(())
""")
                run(cli, "check", src, error=code if hazard in pairs else None)

    # Equality on the first iteration cannot survive an independent
    # mutation on the back edge or an exit through break.
    for exit_kind in ("continue", "break"):
        src.write_text(header + f"""function bad(x: Int):
    val a = x == 1
    var b = a
    val key = Key(7)
    if a:
        ignore gate(take key)
    for step in [true, false]:
        if step:
            b = not b
            {exit_kind}
        if not b:
            ignore key.value
    if not b:
        ignore key.value
""")
        run(cli, "check", src, error="E_MOVE")

    # Exceed the group limit, then invalidate one of its original members.
    copies = "".join(f"    val copy{i} = a\n" for i in range(20))
    src.write_text(header + flip + f"""function bad(x: Int):
    var a = x == 1
{copies}    val key = Key(7)
    flip(inout a)
    if copy0:
        ignore gate(take key)
    if not a:
        ignore key.value
""")
    run(cli, "check", src, error="E_MOVE")

    # Compare longer branch sequences with concrete execution on all four
    # inputs. Imprecision is measurable, accepting an unsafe path is a bug.
    guards = {
        "a": lambda a, b: a, "not a": lambda a, b: not a,
        "b": lambda a, b: b, "not b": lambda a, b: not b,
        "a and b": lambda a, b: a and b, "a or b": lambda a, b: a or b,
        "not a and b": lambda a, b: not a and b,
        "b and not a": lambda a, b: b and not a,
        "b or not a": lambda a, b: b or not a,
    }
    def unsafe_path(steps, a, b, writes=None):
        moved = False
        pending = True
        for guard, action in steps:
            if not guards[guard](a, b):
                continue
            if action == "a = not a":
                a = not a
            elif action == "b = not b":
                b = not b
            elif action == "b = a":
                b = a
            elif action == "set_flag(inout a, b)":
                a = b if writes is None else next(writes)
            elif action == "ignore r":
                pending = False
            elif action == "r = item(true)":
                if pending:
                    return True
                pending = True
            elif action == "ignore step(failures == {index})?":
                # Each site can fail while all earlier sites succeed.
                if pending:
                    return True
            elif action == "key = Key(7)":
                moved = False
            elif moved:
                return True
            else:
                moved = action == "ignore gate(take key)"
        return False

    # Same signature with a conditional write. No relation can be assumed
    # between replacement and the final flag in this version.
    opaque = flip.replace("    flag = replacement", "    if replacement:\n        flag = false")
    assert opaque != flip

    def accepts(program, error):
        src.write_text(program)
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        assert p.returncode == 0 or (p.returncode == 1 and f"error[{error}]" in p.stderr), (program, p)
        return p.returncode == 0

    for seed, length, error, expected in [
        (1039, 6, "E_MOVE", (110, 92)),
        (1042, 12, "E_MOVE", (74, 66)),
        (1043, 12, "E_MUST_USE", (52, 44)),
    ]:
        if error == "E_MOVE":
            operations = ("ignore gate(take key)", "key = Key(7)", "ignore key.value")
            start = """function trial(x: Bool, y: Bool):
    var a = x
    var b = y
    var key = Key(7)
"""
            end = ""
        else:
            operations = ("ignore r", "r = item(true)", "ignore step(failures == {index})?")
            start = definitions + """function trial(x: Bool, y: Bool, failures: Int) -> Result[Unit, Bool]:
    var a = x
    var b = y
    var r = item(true)
"""
            end = "    ignore r\n    return Ok(())\n"
        actions = ("a = not a", "b = not b", "set_flag(inout a, b)", "b = a") + operations
        rng = random.Random(seed)
        safe = accepted = opaque_safe = opaque_accepted = 0
        for _ in range(400):
            steps = [(rng.choice(tuple(guards)), rng.choice(actions)) for _ in range(length - 2)]
            steps.insert(1, (rng.choice(("a", "b", "a and b")), operations[0]))
            steps.append((rng.choice(("not a", "not b", "a or b")), operations[2]))
            unsafe = any(unsafe_path(steps, a, b) for a, b in product((False, True), repeat=2))
            # Without a callee summary every executed inout can return either bit.
            count = sum(action == "set_flag(inout a, b)" for _, action in steps)
            opaque_unsafe = any(unsafe_path(steps, a, b, iter(bits))
                                for a, b, *bits in product((False, True), repeat=2 + count))
            assert not unsafe or opaque_unsafe
            opaque_safe += not opaque_unsafe
            trial = start + "".join(f"    if {guard}:\n        {action.format(index=i)}\n"
                                    for i, (guard, action) in enumerate(steps)) + end
            ok = accepts(header + flip + trial, error)
            unknown_ok = accepts(header + opaque + trial, error) if count else ok
            assert ok == (not unsafe), steps
            assert not opaque_unsafe or not unknown_ok, steps
            safe += not unsafe
            accepted += ok
            opaque_accepted += unknown_ok
        assert (safe, opaque_safe) == expected
        assert opaque_accepted == opaque_safe, opaque_accepted
        print(f"Branch sequences ({length} guards, {error}): {accepted}/{safe} safe accepted, {400-safe} unsafe rejected, "
              f"{opaque_accepted}/{opaque_safe} accepted for arbitrary writes")

    # Compare alias analysis with the concrete addresses for every assignment
    # of i and j. A third row would introduce no additional equality patterns.
    fixture = Path(__file__).parent / "fixtures" / "nested_access.lsyn"
    prefix = fixture.read_text().split("    copy(inout xs")[0]
    rows = list(product(range(2), repeat=2))
    invoke = "".join(f"exercise({i}, {j})\n" for i, j in rows)
    for left, right in product(("0", "1", "i", "j"), repeat=2):
        indices = [{"0": 0, "1": 1, "i": i, "j": j} for i, j in rows]
        for a, b, reverse in product("ab", "ab", (False, True)):
            dest = f"xs[{left}].pair.{a}"
            read = f"xs[{right}].pair.{b}"
            call = f"fill({read}, inout {dest})" if reverse else f"copy(inout {dest}, {read})"
            src.write_text(prefix + f"    {call}\n    assert {dest} == {read}\n" + invoke)
            if any((v[left], a) == (v[right], b) for v in indices):
                run(cli, "check", src, error="E_ACCESS")
            else:
                run(cli, "start", src)

    # All four index assignments run for every accepted pair of writes.
    writes = prefix.replace("inout dest: Int, borrow src", "inout dest: Int, inout src")
    for left, right, a, b in product(("0", "1", "i", "j"), ("0", "1", "i", "j"), "ab", "ab"):
        dest = f"xs[{left}].pair.{a}"
        other = f"xs[{right}].pair.{b}"
        src.write_text(writes + f"    copy(inout {dest}, inout {other})\n    assert {dest} == {other}\n" + invoke)
        overlap = a == b and not (left.isdigit() and right.isdigit() and left != right)
        if overlap:
            run(cli, "check", src, error="E_ACCESS")
        else:
            run(cli, "start", src)

    joint = fixture.with_name("joint_writeback.lsyn")
    for mode in ("start", "start-jit"):
        run(cli, mode, joint)
        for invalid in (joint.read_text().replace("exercise(0, 0)", "exercise(0, 1)"),
                        joint.read_text().replace("y += 5", "y += 4"),
                        joint.read_text().replace("grid[j][0].a", "grid[1 - j][0].a")):
            src.write_text(invalid)
            run(cli, mode, src, error="E_INVARIANT")

    triple = """struct Row:
    var a: Int
    var b: Int
    var c: Int

function change(inout x: Int, inout y: Int, inout z: Int):
    x += 1
    y += 1
    z += 1

function exercise(i: Int):
    var xs = [Row(1, 1, 1)]
    change(inout xs[i].a, inout xs[0].b, inout xs[0].c)
    assert xs[0].a == 2 and xs[0].b == 2 and xs[0].c == 2

exercise(0)
"""
    src.write_text(triple)
    run(cli, "start", src)
    guarded = triple.replace("var c: Int", "var c: Int\n    invariant a == b and b == c")
    for field in "abc":
        src.write_text(guarded.replace("xs[i]", "xs[0]").replace(f"xs[0].{field}", f"xs[i].{field}", 1))
        run(cli, "start", src)
    src.write_text(guarded.replace("xs[i]", "xs[0]"))
    run(cli, "start", src)

    grouped = fixture.with_name("grouped_writeback.lsyn")
    # Four row selectors exercise all 15 partitions, including two pairs.
    # Split the equal triple across two inner rows to break its invariant.
    src.write_text(grouped.read_text().replace("nested(1, 1, 1)", "nested(1, 1, 0)"))
    for mode in ("start", "start-jit"):
        run(cli, mode, grouped)
        run(cli, mode, src, error="E_INVARIANT")
    for level in ("-O0", "-O2"):
        run(cli, "build", level, src, app)
        run(app, error="E_INVARIANT")
    src.write_text(grouped.read_text().replace("inout rows[k].c", "inout rows[k].a"))
    run(cli, "check", src, error="E_ACCESS")
