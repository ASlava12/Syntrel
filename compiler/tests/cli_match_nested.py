"""Nested literal filtering must preserve whole rows, origins and witnesses."""
import itertools
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def program(subject, arms):
    return f"function read(item: {subject}) -> Int:\n    return match item:\n" + "".join(
        f"        case {arm}:\n            {i}\n" for i, arm in enumerate(arms))


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "main.lsyn"

    def check(subject, arms, error=None):
        src.write_text(program(subject, arms))
        result = subprocess.run([cli, "check", "--trace", src], capture_output=True, text=True, timeout=30)
        assert result.returncode == int(error is not None), (subject, arms[:8], result.stderr[:800])
        if error:
            assert f"error[{error}]" in result.stderr, (subject, arms[:8], result.stderr[:800])
        return result.stderr

    check("Option[UInt[10]]", [f"Some({i})" for i in range(1024)] + ["None"])
    check("Result[UInt[9], UInt[9]]", [f"{tag}({i})" for tag in ("Ok", "Err") for i in range(512)])
    check("(Bool, UInt[9])", [f"({b}, {i})" for b in ("true", "false") for i in range(512)])
    check("Option[(Int, Bool)]", [f"Some(({i}, _))" for i in range(600)] + ["_"])
    grid = [f"({i}, {j})" for i, j in itertools.product(range(64), repeat=2)]
    check("(UInt[6], UInt[6])", grid)
    grid.remove("(31, 57)")
    msg = check("(UInt[6], UInt[6])", grid, "E_MATCH")
    assert "(31, 57)" in msg, msg

    # Wildcard row inside a run of literal rows. Every first-column
    # value occurs, yet one pair is missing from the second column.
    subject = "(UInt[9], UInt[2])"
    arms = [f"({i}, {j})" for i, j in itertools.product(range(512), range(1, 4))]
    arms.insert(700, "(_, 0)")
    arms.remove("(255, 3)")
    msg = check(subject, arms, "E_MATCH")
    assert "(255, 3)" in msg, msg
    check(subject, arms + ["(255, 3)"])
    msg = check(subject, arms + ["(255, 0)"], "E_PATTERN")
    assert "main.lsyn:1403:14" in msg, msg

    # The same named field can occupy different source positions.
    subject = "Option[record(a: Int, z: Int)]"
    arms = ["Some(record(z = 2, a = 1))", "Some(record(a = 2, z = 1))"]
    msg = check(subject, arms + ["Some(record(a = 1, z = 2))"], "E_PATTERN")
    assert "main.lsyn:3:14" in msg and "main.lsyn:5:14" not in msg, msg
    partial = ["Some(record(z = 1, *_))", "Some(record(a = 2, z = 2))",
               "Some(record(a = 1, *_))", "Some(record(z = 2, a = 0)) if false"]
    check(subject, partial + ["Some(record(z = 2, a = 0))", "_"])
    msg = check(subject, partial + ["Some(record(z = 2, a = 1))"], "E_PATTERN")
    assert "main.lsyn:7:14" in msg, msg
    check("Result[Text, Bytes]", ['Ok("a")', 'Err(b"a")', 'Ok("b")', 'Err(b"c")', "Ok(_) | Err(_)"])

    # All four (flag, error) combinations. A rest and an explicit
    # wildcard must agree, including when a sibling narrows the domain.
    subject = "record(done: Bool, status: Result[Int, Bool])"
    flags = ("false", "true")
    errors = list(itertools.product(flags, repeat=2))
    for mask in range(16):
        prior = [f"record(status = Err({err}), done = {flag})"
                 for i, (flag, err) in enumerate(errors) if mask & (1 << i)]
        for flag in (*flags, "_"):
            safe = all(mask & (1 << i) for i, (f, _) in enumerate(errors) if flag in ("_", f))
            for rest in ("*_", "status = _"):
                arms = prior + [f"record(done = {flag}, {rest})"]
                if flag != "_":
                    arms.append("record(status = Ok(_) | Err(_), *_)")
                msg = check(subject, arms, None if safe else "E_MUST_USE")
                if not safe and rest == "*_":
                    assert "field 'status'" in msg, msg
    check(subject, ["record(status = Err(_), *_) if false", "record(*_)"], "E_MUST_USE")
    check(subject, ["record(*_) if false", "record(status = Ok(_) | Err(_), *_)"])
    check(subject, ["record(status = Err(_), done = true)",
                    "record(done = true, *_) | record(done = false, *_)"], "E_MUST_USE")
    check(subject, ["record(status = Err(_), *_)",
                    "record(done = true, *_) | record(done = false, *_)"])
    nested = "Option[record(first: Option[Result[Int, Bool]], second: Result[Int, Bool])]"
    prior = ["Some(record(first = Some(Err(_)), second = Ok(_) | Err(_)))"]
    msg = check(nested, prior + ["Some(record(*_))", "None"], "E_MUST_USE")
    assert "field 'second'" in msg, msg
    check(nested, prior + ["Some(record(second = Err(_), *_))", "Some(record(*_))", "None"])

    # Differential check against the finite domain. Verify each citation
    # independently, including mixed variants and guarded/alternative rows.
    subject = "Option[Result[(UInt[2], UInt[2]), UInt[2]]]"
    values = range(4)
    ok = set(itertools.product(values, repeat=2))
    err = set(values)
    domain = {None} | err | ok
    cases = {"None": {None}, "Some(_)": ok | err, "_": domain, "Some(Err(_))": err}
    for x in values:
        cases[f"Some(Err({x}))"] = {x}
    for x, y in itertools.product([*values, "_"], repeat=2):
        cases[f"Some(Ok(({x}, {y})))"] = {
            (a, b) for a, b in ok if x in (a, "_") and y in (b, "_")}
    cases["Some(Ok((1, _))) | Some(Err(2))"] = {(1, b) for b in values} | {2}
    cases["Some(Ok((0 | 2, 1)))"] = {(0, 1), (2, 1)}
    # All subsets of the four possible errors. Guarded rows cannot
    # discharge an error, and a guard that never selects cannot lose one.
    for mask in range(16):
        handled = [f"Some(Err({x}))" for x in values if mask & (1 << x)]
        check(subject, handled + ["Some(_)", "None"], None if mask == 15 else "E_MUST_USE")
        check(subject, handled + ["Some(_) if false", "_"], None if mask == 15 else "E_MUST_USE")
        if mask != 15:
            check(subject, handled + ["Some(Err(_)) if false", "Some(_)", "None"], "E_MUST_USE")

    rng = random.Random(425)
    for trial in range(300):
        seen, prior, arms = set(), {}, []
        order = rng.sample(list(cases), rng.randint(2, 12))
        if trial % 2:
            order.append("_")
        for i, pattern in enumerate(order):
            guard = rng.randrange(5) == 0
            arms.append(pattern + (" if false" if guard else ""))
            covered = cases[pattern]
            if covered <= seen:
                msg = check(subject, arms, "E_PATTERN")
                sites = [int(x) for x in re.findall(r"main\.lsyn:(\d+):", msg)]
                assert sites[0] == 3 + 2 * i, (arms, msg)
                assert sites[1:] == sorted(set(sites[1:])), (arms, msg)
                assert covered <= set().union(*(prior[line] for line in sites[1:])), (arms, msg)
                break
            if not guard:
                if pattern in ("Some(_)", "_") and err - seen:
                    check(subject, arms, "E_MUST_USE")
                    # Keep testing the same coverage matrix with an explicit
                    # tag check, so later unreachable-row citations still run.
                    arms[-1] = "Some(Ok(_) | Err(_))" + (" | None" if pattern == "_" else "")
                prior[3 + 2 * i] = covered
                seen.update(covered)
        else:
            check(subject, arms, None if seen == domain else "E_MATCH")

    # A fully covered finite payload can execute without a fallback.
    arms = [f"Some(({x}, {b}))" for x in range(256) for b in ("false", "true")]
    src.write_text(program("Option[(UInt[8], Bool)]", arms + ["None"]) + """
@test
function select_payload():
    assert read(Some((0, false))) == 0
    assert read(Some((127, true))) == 255
    assert read(Some((255, true))) == 511
    assert read(None) == 512
""")
    def run_backends():
        for mode in ("--both", "--aot"):
            result = subprocess.run([cli, "test", mode, src], capture_output=True, text=True, timeout=60)
            assert result.returncode == 0 and "1 passed" in result.stdout, result

    run_backends()

    # Full alternatives in independent positions must not multiply the
    # search. Only the last Bool distinguishes these two rows.
    for typ, choice in (("Bool", "false | true"), ("UInt[2]", "3 | 1 | 0 | 2"),
                        ("Option[Bool]", "Some(_) | None"), ("Int", "0 | _")):
        subject = "(" + (typ + ", ") * 20 + "Bool)"
        pair = ["(" + (choice + ", ") * 20 + b + ")" for b in ("false", "true")]
        check(subject, pair)
        check(subject, pair + ["_"], "E_PATTERN")
        msg = check(subject, pair[:1], "E_MATCH")
        assert "(" + "_, " * 20 + "true)" in msg, msg

    # Counting arms alone would incorrectly mark these as exhaustive.
    check("(Option[Bool], Bool)", ["(Some(true) | Some(false), _)", "(None, _)"])
    check("(Option[Bool], Bool)", ["(Some(true) | None, _)", "(Some(false), _)"])
    check("(UInt[2], Bool)", ["(0 | 2 | 3, _)", "(1, _)"])
    check("(Bool, Bool)", ["(false | true, _) if false", "_"])
    msg = check("(Bool, Bool)", ["(false | true | false, _)", "_"], "E_PATTERN")
    assert "unreachable alternative" in msg, msg


    # Coverage may ignore the choice, but lowering must still bind the
    # right payload under the same name in either alternative.
    src.write_text("""function take_value(item: (Result[Int, Int], Bool)) -> Int:
    return match item:
        case (Ok(value) | Err(value), true):
            value
        case (Err(value) | Ok(value), false):
            -value

struct Packet:
    urgent: Bool
    outcome: Result[Int, Bool]

function dispatch(packet: Packet) -> Int:
    return match packet:
        case Packet(urgent = true, outcome = Err(_)):
            1
        case Packet(outcome = _, urgent = true) | Packet(false, Ok(_)):
            2
        case Packet(false, Err(_)):
            3

@test
function alternatives_bind_payloads():
    assert dispatch(Packet(true, Err(false))) == 1
    assert dispatch(Packet(true, Ok(9))) == 2
    assert dispatch(Packet(false, Ok(9))) == 2
    assert dispatch(Packet(false, Err(false))) == 3
    assert take_value((Ok(10), true)) == 10
    assert take_value((Err(20), true)) == 20
    assert take_value((Ok(30), false)) == -30
    assert take_value((Err(40), false)) == -40
""")
    run_backends()

    # Equal row sets for 1 and 2 can be checked once per column. A late
    # value 3 still admits a tuple that the first arm cannot match.
    width = 24
    subject = "(" + "UInt[2], " * width + "Bool)"

    def repeated(cell, last):
        return "(" + (cell + ", ") * width + last + ")"

    earlier = [repeated("0 | 1 | 2", "true"), repeated("1 | 2 | 3", "false")]
    msg = check(subject, earlier + [repeated("1 | 2", "_"), "_"], "E_PATTERN")
    assert re.findall(r"main\.lsyn:(\d+):", msg) == ["7", "3", "5"], msg
    check(subject, earlier + [repeated("1 | 2 | 3", "_"), "_"])

    # Check all branches of a full finite domain, including the final
    # wildcard query. The first low digit determines the matching row.
    subject = "(" + ", ".join(["UInt[2]"] * width) + ")"
    arms = ["(" + ", ".join(["2 | 3"] * i + ["0 | 1"] + ["_"] * (width - i - 1)) + ")"
            for i in range(width)]
    high = "(" + ", ".join(["2 | 3"] * width) + ")"
    check(subject, arms + [high])
    msg = check(subject, arms + [high, "_"], "E_PATTERN")
    assert "25 earlier cases" in msg, msg
    msg = check(subject, arms, "E_MATCH")
    assert "(" + ", ".join(["2"] * width) + ")" in msg, msg

    # Two local rows expanded from the same source arm have different
    # tails. Reusing the arm number as the grouping key loses a real gap.
    subject = "(UInt[2], Bool)"
    split = "(0 | 1, true) | (2 | 3, false)"
    check(subject, [split, "(0 | 2, true)", "_"])
    msg = check(subject, [split, "(_, false)"], "E_MATCH")
    assert "(2, true)" in msg, msg
    check(subject, [split, "(_, false)", "(2 | 3, true)"])

    # Differential check of overlap, guarded rows and multiple local
    # rows per origin. Check every value represented by a witness.
    rng = random.Random(428)
    subject = "(UInt[2], UInt[2], Bool)"
    digits, flags = "0123", ("false", "true")
    domain = set(itertools.product(digits, digits, flags))

    def rectangle():
        columns = [rng.sample(digits, rng.randint(1, 4)) for _ in range(2)]
        columns.append(rng.sample(flags, rng.randint(1, 2)))
        cells = ["_" if len(col) == size else " | ".join(col)
                 for col, size in zip(columns, (4, 4, 2))]
        return "(" + ", ".join(cells) + ")", set(itertools.product(*columns))

    for trial in range(300):
        seen, prior, arms = set(), {}, []
        for i in range(rng.randint(2, 9)):
            pattern, covered = rectangle()
            if rng.randrange(3) == 0:
                other, extra = rectangle()
                if not extra <= covered:
                    pattern += " | " + other
                    covered.update(extra)
            guard = rng.randrange(5) == 0
            arms.append(pattern + (" if false" if guard else ""))
            if covered <= seen:
                msg = check(subject, arms, "E_PATTERN")
                sites = [int(x) for x in re.findall(r"main\.lsyn:(\d+):", msg)]
                assert sites[0] == 3 + 2 * i, (arms, msg)
                assert covered <= set().union(*(prior[line] for line in sites[1:])), (arms, msg)
                break
            if not guard:
                prior[3 + 2 * i] = covered
                seen.update(covered)
        else:
            if trial % 2 and seen != domain:
                arms.append("_")
                seen.update(domain)
            msg = check(subject, arms, None if seen == domain else "E_MATCH")
            if seen != domain:
                match = re.search(r"coverage of pattern \(([^)]+)\)", msg)
                if not seen and not match:
                    continue
                assert match, (arms, msg)
                cells = match[1].split(", ")
                witness = {item for item in domain if all(a in (b, "_") for a, b in zip(cells, item))}
                assert len(cells) == 3 and witness and witness.isdisjoint(seen), (arms, msg)

    # Non-numeric literals use the same local row grouping. Equal prefixes
    # and embedded zero bytes must not merge distinct values.
    for typ, literals in (("Text", ['"ёж"', '"ёжик"', '"я"', '""']),
                          ("Bytes", ['b""', 'b"x"', r'b"x\x00"', r'b"x\x00y"']),
                          ("Char", ["'a'", "'ё'", "'я'", "'λ'"])):
        subject = "(" + (typ + ", ") * width + "Bool)"
        a, b, c, d = literals
        earlier = [repeated(" | ".join([a, b, c]), "true"), repeated(" | ".join([b, c, d]), "false")]
        msg = check(subject, earlier + [repeated(b + " | " + c, "_"), "_"], "E_PATTERN")
        assert "2 earlier cases" in msg, msg
        check(subject, earlier + [repeated(b + " | " + d, "_"), "_"])

    src.write_text(program("(UInt[2], UInt[2], Bool)", [
        "(0 | 1 | 2, 0 | 1, true)",
        "(1 | 2 | 3, 1 | 2, false)",
        "(1 | 2, 0 | 1 | 2, _)",
        "_",
    ]) + """
@test
function overlapping_choices():
    assert read((1, 1, true)) == 0
    assert read((1, 1, false)) == 1
    assert read((2, 2, true)) == 2
    assert read((2, 0, false)) == 2
    assert read((0, 3, false)) == 3
""")
    run_backends()

    # Constructors and tuple choices can select the same remaining rows
    # even with different tags, payloads, or order of alternatives.
    for typ, left, right, extra in (
        ("Option[Bool]", "Some(false)", "None", "Some(true)"),
        ("Option[Bool]", "Some(false)", "Some(true)", "None"),
        ("(Bool, Bool)", "(false, _)", "(true, false)", "(true, true)"),
    ):
        subject = "(" + (typ + ", ") * width + "Bool)"
        forward = left + " | " + right
        reverse = right + " | " + left
        earlier = [repeated(forward, "true"), repeated(reverse, "false")]
        msg = check(subject, earlier + [repeated(reverse, "_"), "_"], "E_PATTERN")
        assert re.findall(r"main\.lsyn:(\d+):", msg) == ["7", "3", "5"], msg
        check(subject, earlier + [repeated(left + " | " + extra, "_"), "_"])

    # Neither earlier Some pattern covers Some((_, true)) alone.
    # Dropping a partially matched head would lose the remaining gap.
    subject = "(Option[(Bool, Bool)], Bool)"
    earlier = ["(Some((false, _)), true)", "(None, true)"]
    wanted = "(Some((_, true)) | None, true)"
    check(subject, earlier + [wanted, "_"])
    msg = check(subject, earlier + ["(Some((true, true)), true)", wanted, "_"], "E_PATTERN")
    assert re.findall(r"main\.lsyn:(\d+):", msg) == ["9", "3", "5", "7"], msg
    # Two alternatives can overlap in one payload field and disagree
    # in another. Exhaust the small domain including None and both flags.
    rng = random.Random(429)
    bits = ("false", "true")
    payloads = {None, *itertools.product(bits, repeat=2)}
    domain = set(itertools.product(payloads, bits))
    choices = {"None": {None}}
    for a, b in itertools.product((*bits, "_"), repeat=2):
        choices[f"Some(({a}, {b}))"] = {
            (x, y) for x, y in itertools.product(bits, repeat=2) if a in (x, "_") and b in (y, "_")}
    for trial in range(300):
        seen, prior, arms = set(), {}, []
        for i in range(rng.randint(2, 8)):
            first, second = rng.sample(list(choices), 2)
            cell = first
            accepted = choices[first].copy()
            if choices[second] - accepted and rng.randrange(4):
                cell += " | " + second
                accepted.update(choices[second])
            flag = rng.choice((*bits, "_"))
            covered = set(itertools.product(accepted, bits if flag == "_" else [flag]))
            guard = rng.randrange(5) == 0
            arms.append(f"({cell}, {flag})" + (" if false" if guard else ""))
            if covered <= seen:
                msg = check(subject, arms, "E_PATTERN")
                sites = [int(x) for x in re.findall(r"main\.lsyn:(\d+):", msg)]
                assert sites[0] == 3 + 2 * i, (arms, msg)
                assert covered <= set().union(*(prior[line] for line in sites[1:])), (arms, msg)
                break
            if not guard:
                prior[3 + 2 * i] = covered
                seen.update(covered)
        else:
            if trial % 2 and seen != domain:
                arms.append("_")
                seen.update(domain)
            check(subject, arms, None if seen == domain else "E_MATCH")

    # Compare named fields by their declared index, including omitted ones.
    subject = "(" + "record(a: Bool, z: Bool), " * width + "Bool)"
    prior = "record(a = false, *_) | record(a = true, z = false)"
    earlier = [repeated(prior, flag) for flag in ("true", "false")]
    reordered = "record(z = _, a = false) | record(z = false, a = true)"
    msg = check(subject, earlier + [repeated(reordered, "_"), "_"], "E_PATTERN")
    assert re.findall(r"main\.lsyn:(\d+):", msg) == ["7", "3", "5"], msg
    wider = "record(z = _, a = false) | record(a = true, *_)"
    check(subject, earlier + [repeated(wider, "_")])
    check(subject, earlier + [repeated(wider, "_"), "_"], "E_PATTERN")
    partial = "record(z = true, a = false) | record(a = true, *_)"
    check(subject, earlier + [repeated(partial, "_"), "_"])

    # A full projection can span several fields. Matching the number
    # of combinations is insufficient if the field sets are different.
    subject = "(" + "(Bool, Bool, Bool), " * width + "Bool)"
    all_pairs = " | ".join(f"({a}, _, {b})" for a, b in itertools.product(bits, repeat=2))
    check(subject, [repeated(all_pairs, flag) for flag in bits])
    partial = "(false, _, false) | (false, _, true) | (true, _, false) | (true, true, _)"
    check("(Bool, Bool, Bool)", [partial, "(true, false, true)"])
    check("(Bool, Bool)", ["(false, _) | (_, true)", "(true, false)"])

    # Pairing disjoint literals must scale like writing separate arms.
    for subject, template in [
        ("Option[UInt[10]]", "Some({} | {})"),
        ("Option[UInt[10]]", "Some({}) | Some({})"),
        ("List[Int]", "[{} | {}, *_]"),
        ("List[Int]", "[*_, {}] | [*_, {}]"),
        ("(Int, Bool)", "({}, true) | ({}, false)"),
        ("Option[Text]", 'Some("a{}" | "a{}")'),
        ("Option[List[Int]]", "Some([_, {}, *_] | [_, {}, *_])"),
    ]:
        groups = [template.format(i, i + 1) for i in range(0, 1024, 2)]
        last = "None" if subject == "Option[UInt[10]]" else "_"
        check(subject, groups + [last])
        msg = check(subject, groups + [groups[42], last], "E_PATTERN")
        assert re.findall(r"main\.lsyn:(\d+):", msg) == ["1027", "87"], msg
        if last == "None":
            check(subject, groups[:-1] + [last], "E_MATCH")

    for width in (8, 32, 128, 512, 1024):
        batches = [range(i, i + width) for i in range(0, 1024, width)]
        inside = ["Some(" + " | ".join(map(str, batch)) + ")" for batch in batches]
        outside = [" | ".join(f"Some({i})" for i in batch) for batch in batches]
        for arms in (inside, outside):
            check("Option[UInt[10]]", arms + ["None"])

    check("(Int, Bool)", ["(0, true) | (1, false)", "(0, false)", "_"])
    check("(Int, Bool)", ["(_, true) | (1, false)", "(2, true)", "_"], "E_PATTERN")
    check("Option[Int]", ["None | Some(0)", "None", "_"], "E_PATTERN")
    check("Option[Int]", ["Some(0 | 1)", "Some(1 | 2)", "Some(0 | 2)", "_"], "E_PATTERN")

    # Compare nested alternatives with all 17 possible inputs. Each
    # diagnostic must cite enough unguarded rows to cover its whole arm.
    subject = "Option[(UInt[2], UInt[2])]"
    values = range(4)
    pairs = set(itertools.product(values, repeat=2))
    domain = pairs | {None}
    cells = {"_": set(values), **{str(i): {i} for i in values}}
    cells.update({f"{a} | {b}": {a, b} for a, b in itertools.combinations(values, 2)})
    choices = {"None": {None}}
    for a, b in itertools.product(cells, repeat=2):
        choices[f"Some(({a}, {b}))"] = set(itertools.product(cells[a], cells[b]))
    rng = random.Random(435)
    for trial in range(300):
        seen, prior, arms = set(), {}, []
        for i in range(rng.randint(2, 9)):
            first, second = rng.sample(list(choices), 2)
            arm, covered = first, choices[first].copy()
            if choices[second] - covered and rng.randrange(3):
                arm += " | " + second
                covered.update(choices[second])
            guard = rng.randrange(5) == 0
            arms.append(arm + (" if false" if guard else ""))
            if covered <= seen:
                msg = check(subject, arms, "E_PATTERN")
                sites = [int(x) for x in re.findall(r"main\.lsyn:(\d+):", msg)]
                assert sites[0] == 3 + 2 * i, (arms, msg)
                assert covered <= set().union(*(prior[line] for line in sites[1:])), (arms, msg)
                break
            if not guard:
                prior[3 + 2 * i] = covered
                seen.update(covered)
        else:
            check(subject, arms, None if seen == domain else "E_MATCH")
