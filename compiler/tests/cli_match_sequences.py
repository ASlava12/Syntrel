"""Alternative list and array patterns preserve lengths, row origins and bindings."""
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
        f"        case {arm}:\n" + ("            ignore pending\n" if arm == "pending" else "") +
        f"            {i}\n" for i, arm in enumerate(arms))


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "main.lsyn"

    def check(subject, arms, error=None):
        src.write_text(program(subject, arms))
        result = subprocess.run([cli, "check", "--trace", src], capture_output=True, text=True, timeout=20)
        assert result.returncode == int(error is not None), (subject[:80], arms[0][:80], result.stderr[:500])
        if error:
            assert f"error[{error}]" in result.stderr, (subject[:80], result.stderr[:500])
        return result.stderr

    # Cross every possible gap position with empty and nonempty rests.
    result_type = "Result[Int, Bool]"
    for explicit in range(5):
        for split in range(explicit + 1):
            cells = ["Ok(_)"] * explicit
            cells.insert(split, "*_")
            arm = "[" + ", ".join(cells) + "]"
            msg = check(f"List[{result_type}]", [arm], "E_MUST_USE")
            assert f"starting at index {split} if the range is nonempty" in msg, msg
            assert "through" not in msg, msg
            for width in (1, 3):
                msg = check(f"Array[{result_type}, {explicit + width}]", [arm], "E_MUST_USE")
                where = f"index {split}." if width == 1 else f"indices {split} through {split + width - 1}."
                assert "elements at " + where in msg, msg
                assert f"main.lsyn:3:{14 + arm.index('*_')}" in msg, msg
            if explicit:
                check(f"Array[{result_type}, {explicit}]", [arm, "pending"])
            else:
                check(f"Array[{result_type}, 0]", [arm])
    for subject, arm in [
        ("List[Result[Int, Bool]]", "[Ok(value), *_] if value == 9"),
        ("List[Option[Result[Int, Bool]]]", "[None, *_]"),
        ("Array[Result[Int, Bool], 2]", "[Ok(_), *tail]"),
        ("Array[Result[Int, Bool], 2]", "[Ok(_), *_, Err(_)] | [Err(_), *_]"),
        ("Option[List[Result[Int, Bool]]]", "Some([*_, Ok(_)])"),
        ("List[Array[Result[Int, Bool], 2]]", "[[Ok(_), *_]]"),
    ]:
        check(subject, [arm], "E_MUST_USE")
    check("Array[Result[Int, Bool], 1]", ["[Ok(_), *_, Err(_)]"], "E_PATTERN")

    # For every nonempty gap of a triple, enumerate every subset of
    # matching error rows. The all-Ok gap remains reachable. Compare the
    # rest against both an explicit expansion and a finite-domain oracle.
    triple = "Array[Result[Int, Bool], 3]"
    for width in range(1, 4):
        for start in range(4 - width):
            def pattern(middle):
                return "[" + ", ".join(["Ok(_)"] * start + list(middle) +
                                       ["Err(_)"] * (3 - start - width)) + "]"
            errors = list(itertools.product(("Ok(_)", "Err(_)"), repeat=width))[1:]
            for mask in range(1 << len(errors)):
                handled = [pattern(tags) for i, tags in enumerate(errors) if mask & (1 << i)]
                remaining = [tags for i, tags in enumerate(errors) if not mask & (1 << i)]
                expected = "E_MUST_USE" if remaining else None
                for middle in (["*_"], ["_"] * width):
                    arms = handled + [pattern(middle)] + (["pending"] if width < 3 else [])
                    msg = check(triple, arms, expected)
                    if remaining and middle == ["*_"]:
                        index = start + min(tags.index("Err(_)") for tags in remaining)
                        assert f"index {index}." in msg, (arms, msg)

    # The first gap slot is fully covered, the next is missing Err(false).
    msg = check("Array[Result[Int, Bool], 4]",
                ["[Ok(_), Err(_), Ok(_) | Err(_), Ok(_)]",
                 "[Ok(_), Ok(_), Err(true), Ok(_)]", "[Ok(_), *_, Ok(_)]", "pending"], "E_MUST_USE")
    assert "Check index 2." in msg and "Err(false)" in msg and "earlier cases" in msg, msg

    prior = "[Ok(_), Err(_), Ok(_)]"
    gap = "[Ok(_), *_, Ok(_)]"
    check(triple, [prior, gap, "pending"])
    for partial in (prior + " if false", prior.replace("Err(_)", "Err(true)"),
                    "[Err(_), Err(_), Ok(_)]", "[Ok(_), Err(_), Err(_)]"):
        check(triple, [partial, gap, "pending"], "E_MUST_USE")
    check(triple, [prior, gap.replace("*_", "*tail"), "pending"], "E_MUST_USE")
    check(triple, [prior, gap + " | [Err(_), *_, Ok(_)]", "pending"], "E_MUST_USE")
    check(triple, [prior, "[Err(_), Err(_), Ok(_)]", gap + " | [Err(_), *_, Ok(_)]", "pending"])
    check(f"Option[{triple}]", [f"Some({prior})", f"Some({gap})", "pending"])
    nested = "Array[Option[Result[Int, Bool]], 2]"
    check(nested, ["[Some(Err(_)), None]", "[*_, None]", "pending"])
    check(nested, ["[Some(Err(true)), None]", "[*_, None]", "pending"], "E_MUST_USE")

    # First-error partitions previously exhausted the coverage budget
    # at 48 slots. The last row is essential even after a long Ok prefix.
    for width in (48, 64, 128, 192, 288):
        subject = f"Array[Result[Int, Bool], {width}]"
        def first_error(i):
            return "[" + ", ".join(["Ok(_)"] * i + ["Err(_)"] +
                                   ["Ok(_) | Err(_)"] * (width - i - 1)) + "]"
        prior = [first_error(i) for i in range(width)]
        check(subject, prior + ["[*_]"])
        msg = check(subject, prior[:-1] + ["[*_]"], "E_MUST_USE")
        assert f"Check index {width - 1}." in msg, msg
        if width == 64:
            check(subject, prior + ["[" + ", ".join(["_"] * width) + "]"])
            check(subject, prior + ["_"])
            msg = check(subject, prior[:-1] + [prior[-1] + " if false", "_"], "E_MUST_USE")
            assert "value[63].Err" in msg, msg

            msg = check(subject, prior + [prior[-1]], "E_PATTERN")
            assert "main.lsyn:129:14" in msg, msg
            check(subject, prior, "E_MATCH")
        if width in (64, 192):
            # A partial payload row must never stand in for the whole tag.
            partial = prior[-1].replace("Err(_)", "Err(true)")
            other = prior[-1].replace("Err(_)", "Err(false)")
            msg = check(subject, prior[:-1] + [partial, "[*_]"], "E_MUST_USE")
            assert f"Check index {width - 1}." in msg, msg
            check(subject, prior[:-1] + [partial, other, "[*_]"])

        if width == 192:
            # One payload restriction in an otherwise proven prefix used
            # to force the entire array back through the general matrix.
            restricted = prior[-1].replace("Ok(_)", "Ok(1)", 1)
            msg = check(subject, prior[:-1] + [restricted, "[*_]"], "E_MUST_USE")
            assert "Check index 191." in msg, msg
            split = [prior[-1].replace("Ok(_)", f"Ok({flag})", 1) for flag in ("false", "true")]
            check(subject.replace("Int", "Bool"), prior[:-1] + split + ["[*_]"])

    # Only complementary tags with no payload constraints or captures
    # are unconditional discards. A duplicate remains unreachable.
    single = "Array[Result[Int, Bool], 1]"
    check(single, ["[Ok(_) | Ok(_)]", "[Err(_)]"], "E_PATTERN")
    check(single, ["[Err(_) | Ok(_)]", "[Ok(_)]"], "E_PATTERN")
    check(single, ["[Ok(1) | Err(_)]"], "E_MATCH")
    check(single, ["[Ok(_) | _]"], "E_MUST_USE")
    check(single, ["[Ok(x) | Err(_)]"], "E_PATTERN")
    check("Array[Result[Int, Result[Int, Bool]], 1]", ["[Err(_) | Ok(_)]"], "E_MUST_USE")
    check(triple, ["[Ok(_) | Err(_), *_, Err(_) | Ok(_)]"], "E_MUST_USE")

    # Prior Err arms force the first slot to Ok, but do not determine
    # its payload. Exhaust all subsets of the four possible error pairs.
    pair_type = "Array[Result[Bool, Bool], 2]"
    first = "[Err(_), Ok(_) | Err(_)]"
    errors = list(itertools.product(("false", "true"), repeat=2))
    for mask in range(16):
        rows = [first] + [f"[Ok({x}), Err({y})]" for i, (x, y) in enumerate(errors) if mask & (1 << i)]
        for flag in ("_", "true", "false"):
            safe = all(mask & (1 << i) for i, (x, _) in enumerate(errors) if flag in ("_", x))
            check(pair_type, rows + [f"[Ok({flag}), *_]"] + ([] if flag == "_" else ["pending"]),
                  None if safe else "E_MUST_USE")
    # All subsets of the eight correlated triples. Covering the two
    # payload columns and the error column independently is insufficient.
    flags = ("false", "true")
    triples = list(itertools.product(flags, repeat=3))
    prefix = ["[Err(_), Ok(_) | Err(_), Ok(_) | Err(_)]",
              "[Ok(_), Err(_), Ok(_) | Err(_)]"]
    bools = "Array[Result[Bool, Bool], 3]"
    for mask in range(256):
        rows = [f"[Ok({x}), Ok({y}), Err({z})]" for i, (x, y, z) in enumerate(triples) if mask & (1 << i)]
        check(bools, prefix + rows + ["[*_]"], None if mask == 255 else "E_MUST_USE")

    # The second payload column is introduced late. Earlier rows must
    # receive a wildcard, including when both columns are queried.
    sparse = prefix + ["[Ok(true), Ok(_), Err(true)]", "[Ok(_), Ok(false), Err(false)]"]
    check(bools, sparse + ["[Ok(true), Ok(false), *_]", "pending"])
    check(bools, sparse + ["[Ok(true), Ok(true), *_]", "pending"], "E_MUST_USE")
    msg = check(bools, sparse + ["[Ok(true), Ok(false), Err(_)]"], "E_PATTERN")
    assert set(map(int, re.findall(r"main\.lsyn:(\d+):", msg))) == {7, 9, 11}, msg
    check(bools, sparse + ["[Ok(true), Ok(false), Err(_)] if false"], "E_PATTERN")
    # With all outer tags fixed only the payloads remain.
    all_ok = prefix + ["[Ok(_), Ok(_), Err(_)]", "[Ok(true), Ok(_), Ok(_)]"]
    check(bools, all_ok + ["[Ok(false), *_]"])
    check(bools, all_ok + ["[Ok(true), *_]"], "E_PATTERN")

    # Projection must retain the last position and the original origins.
    split = [first, "[Ok(_), Err(true)]", "[Ok(_), Err(false)]"]
    check(pair_type, split + ["[*_]"])
    msg = check(pair_type, split + ["[*_, Err(_)]"], "E_PATTERN")
    assert set(map(int, re.findall(r"main\.lsyn:(\d+):", msg))) == {3, 5, 7, 9}, msg
    msg = check(pair_type, split + ["[Ok(_), Err(_)]"], "E_PATTERN")
    assert set(map(int, re.findall(r"main\.lsyn:(\d+):", msg))) == {5, 7, 9}, msg
    check(pair_type, [first, "[*_, _]"], "E_MUST_USE")
    check(pair_type, [first, "[_, *_]"], "E_MUST_USE")
    # Ok can contain a further obligation. Neither the prefix summary
    # nor the explicit-constructor shortcut may discard it.
    nested_result = "Array[Result[Result[Int, Bool], Bool], 1]"
    for arm in ("[*_]", "_", "[_]", "[Ok(_)]"):
        check(nested_result, ["[Err(_)]", arm], "E_MUST_USE")
    check(nested_result, ["[Ok(_) | Err(_)]"], "E_MUST_USE")
    check(nested_result, ["[Err(_)]", "[Ok(Err(_))]", "[*_]"])

    # Compare tag-prefix coverage to every input in the finite domain.
    # A query may constrain either end. Previously covered subtrees can
    # be superseded, but the cited arms must still cover the whole query.
    rng = random.Random(1061)
    domain = list(itertools.product(("None", "Some(false)", "Some(true)"), repeat=4))
    def option_row(cells):
        return "[" + ", ".join(cells) + "]"
    def accepted(cells):
        return {v for v in domain if all(a == "_" or a == b or
                (a == "Some(_)" and b.startswith("Some")) for a, b in zip(cells, v))}
    for trial in range(90):
        prior, covered, origins = [], set(), {}
        for _ in range(8):
            cells = rng.choices(["None", "Some(_)"], k=rng.randint(1, 4))
            values = accepted(cells)
            if values <= covered:
                continue
            origins[3 + len(prior)*2] = values
            covered.update(values)
            prior.append(option_row(cells + (["*_"] if len(cells) < 4 else [])))
        cells = rng.choices(["None", "Some(_)", "Some(true)", "_"], k=4)
        values = accepted(cells)
        if trial % 2:
            cells[1:3] = ["*_"]
            values = accepted([cells[0], "_", "_", cells[-1]])
        error = "E_PATTERN" if values <= covered else None if covered | values == set(domain) else "E_MATCH"
        msg = check("Array[Option[Bool], 4]", prior + [option_row(cells)], error)
        if error == "E_PATTERN":
            sites = [int(x) for x in re.findall(r"main\.lsyn:(\d+):", msg)]
            assert sites[0] == 3 + len(prior)*2, msg
            assert values <= set().union(*(origins[line] for line in sites[1:])), msg

    # Probe the exact wildcard path, preserving its siblings and earlier arms.
    pair = "(Bool, Result[Int, Bool])"
    for subject, arms in [
        ("List[Result[Int, Bool]]", ["[Ok(value), _]", "_"]),
        ("Array[Result[Int, Bool], 2]", ["[_, Err(_)]", "_"]),
        ("Option[Result[Int, Bool]]", ["Some(_)", "None"]),
        ("Result[Result[Int, Bool], Bool]", ["Ok(_)", "Err(_)"]),
        ("Result[Int, Result[Int, Bool]]", ["Err(_)", "Ok(_)"]),
        (pair, ["(false, Err(_))", "(true, _)", "_"]),
        (pair, ["(true, Err(_)) if false", "(true, _)", "_"]),
        (pair, ["(true, Err(true))", "(true, _)", "_"]),
        (pair, ["(true, Ok(_)) | (false, _)", "_"]),
        ("(Bool, Option[Result[Int, Bool]])", ["(true, _)", "_"]),
    ]:
        check(subject, arms, "E_MUST_USE")
    check(result_type, ["Ok(_)", "Err(_)"])
    check(pair, ["(true, Err(_))", "(true, _)", "pending"])
    check(pair, ["(true, Err(_))", "(true, _) | (false, Ok(_))", "pending"])
    check(pair, ["(true, Err(false))", "(true, Err(true))", "(true, _)", "pending"])
    check("List[Result[Int, Bool]]", ["[Ok(_), Err(_)]", "[Ok(value), _]", "pending"])
    check("Option[Result[Int, Bool]]", ["Some(Err(_))", "Some(_)", "None"])
    check("(Bool, Option[Result[Int, Bool]])", ["(true, Some(Err(_)))", "(true, _)", "pending"])

    # A fallback is a handler for a remaining Result tag only if the
    # other tag was exhausted, and no nested error can escape.
    for arms in [["_"], ["Ok(1)", "_"], ["Err(true)", "_"],
                 ["Ok(_) if false", "_"], ["Ok(_) | _"]]:
        check(result_type, arms, "E_MUST_USE")
    for arms in [["Ok(_)", "_"], ["Err(_)", "_"], ["Err(false)", "Err(true)", "_"]]:
        check(result_type, arms)
    check("Result[Int, Result[Int, Bool]]", ["Ok(_)", "_"], "E_MUST_USE")
    check("Result[Result[Int, Bool], Bool]", ["Err(_)", "_"], "E_MUST_USE")
    check("List[Result[Int, Bool]]", ["_"], "E_MUST_USE")
    check("List[Result[Int, Bool]]", ["[Ok(_)]", "_"], "E_MUST_USE")
    check("Option[List[Result[Int, Bool]]]", ["None", "_"], "E_MUST_USE")
    check("Option[Result[Int, Bool]]", ["Some(Err(_))", "_"])
    check("Array[Result[Int, Bool], 0]", ["_"])
    check("Array[Result[Int, Bool], 1]", ["_"], "E_MUST_USE")
    check(pair, ["(true, Err(_))", "_"], "E_MUST_USE")
    check(pair, ["(true, Err(_))", "(false, Err(_))", "_"])

    # Enumerate both tags at each array position. A final wildcard is
    # safe only when every remaining pair is entirely successful.
    pairs = list(itertools.product(("Ok(_)", "Err(_)"), repeat=2))
    for mask in range(15):
        handled = ["[" + ", ".join(tags) + "]" for i, tags in enumerate(pairs) if mask & (1 << i)]
        msg = check("Array[Result[Int, Bool], 2]", handled + ["_"], None if mask == 14 else "E_MUST_USE")
        if mask != 14:
            witness = re.search(r"Possible input pattern: \[([^,]+), ([^\]]+)\]", msg)
            assert witness, msg
            tags = tuple(tag.split("(")[0] for tag in witness.groups())
            index = int(re.search(r"value\[(\d+)\]\.Err", msg)[1])
            assert tags[index] == "Err", msg
            # Every completion of a wildcard must avoid the earlier arms.
            matches = [i for i, pair_tags in enumerate(pairs)
                       if all(tag in ("_", "*_") or actual == tag + "(_)"
                              for tag, actual in zip(tags, pair_tags))]
            assert matches and all(not mask & (1 << i) for i in matches), (mask, msg)

    msg = check("Option[Result[Int, Bool]]", ["Some(Err(true))", "_"], "E_MUST_USE")
    assert "value.Some.Err" in msg and "Possible input pattern: Some(Err(false))" in msg, msg
    assert "Match Ok and Err" not in msg, msg
    msg = check(pair, ["(true, Ok(_)) | (false, _)", "_"], "E_MUST_USE")
    assert "Possible input pattern: (false, Err(_))" in msg, msg
    msg = check("record(done: Bool, status: Result[Int, Bool])", ["_"], "E_MUST_USE")
    assert "value.status.Err" in msg and "status = Err(_)" in msg, msg
    msg = check("Option[List[Result[Int, Bool]]]", ["_"], "E_MUST_USE")
    assert "elements of value.Some" in msg and "Possible input pattern" not in msg, msg
    msg = check("Result[Result[Int, Bool], Bool]", ["Err(_)", "_"], "E_MUST_USE")
    assert "value.Ok.Err" in msg and "Match Ok and Err" not in msg, msg

    # The bounded explanation must preserve the original error and path.
    msg = check("(" + "Bool, " * 200 + "Result[Int, Bool])", ["_"], "E_MUST_USE")
    assert "value[200].Err" in msg and "Possible input pattern" not in msg, msg
    msg = check("(UInt[3], Result[Int, Bool])", ["(0 | 1, _)", "_"], "E_MUST_USE")
    assert "Possible input pattern: (0, Err(_))" in msg, msg

    def check_branch(body, error=None):
        src.write_text("function inspect(item: Result[Int, Bool]):\n" + body + "\n")
        result = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=20)
        assert result.returncode == int(error is not None), (body, result)
        if error:
            assert f"error[{error}]" in result.stderr, (body, result)
            if error == "E_MUST_USE" and body.lstrip().startswith(("if case", "for case", "while case")):
                assert "Possible input pattern: Err(_)" in result.stderr, result.stderr

    check_branch("""    if case Ok(x) = item:
        assert x == 9
    else:
        pass""")
    check_branch("""    if case Ok(x) = item if x > 0:
        pass
    else:
        pass""", "E_MUST_USE")
    check_branch("""    while case Ok(x) = item:
        break""", "E_MUST_USE")
    check_branch("""    for case Ok(x) in [item]:
        pass""", "E_MUST_USE")
    check_branch("""    match item:
        case _:
            assert false""")
    check_branch("""    match item:
        case _:
            assert true""", "E_MUST_USE")

    width = 24

    def repeated(cell, flag):
        return "(" + (cell + ", ") * width + flag + ")"

    lists = "(" + "List[Bool], " * width + "Bool)"
    arrays = "(" + "Array[Bool, 3], " * width + "Bool)"
    for subject, first, second, target in [
        (lists, "[true, *_]", "[]", "[] | [true, *_]"),
        (lists, "[true, *_]", "[*_, false]", "[true, *_] | [*_, false]"),
        (lists, "[false, *_, true]", "[]", "[false, false, *_, true] | []"),
        (lists, "[false, *_, true]", "[]", "[false, true] | []"),
        (arrays, "[true, *_]", "[false, *_, true]", "[true, _, false] | [*_, true]"),
    ]:
        earlier = [repeated(first + " | " + second, "true"), repeated(second + " | " + first, "false")]
        msg = check(subject, earlier + [repeated(target, "_"), "_"], "E_PATTERN")
        assert re.findall(r"main\.lsyn:(\d+):", msg) == ["7", "3", "5"], msg

    for subject, choice in [
        (lists, "[] | [false, *_] | [true, *_]"),
        (lists, "[] | [*_, true] | [*_, false]"),
        (lists, "[] | [_] | [_, *_, _]"),
        (lists, "[] | [true, *_] | [false] | [false, _, *_]"),
        (arrays, "[true, *_] | [false, *_]"),
    ]:
        pair = [repeated(choice, flag) for flag in ("true", "false")]
        check(subject, pair)
        check(subject, pair + ["_"], "E_PATTERN")
        msg = check(subject, pair[:1], "E_MATCH")
        assert repeated("_", "false") in msg, msg

    # Opposite anchors coincide at length one and diverge at length two.
    choice = "[] | [true, *_] | [*_, false]"
    msg = check(lists, [repeated(choice, flag) for flag in ("true", "false")], "E_MATCH")
    assert "[false, true]" in msg, msg
    check("(List[Bool], Bool)", ["([true, *_] | [], _)", "([] | [*_, true], _)", "_"])
    check("(List[Bool], Bool)", ["([true] | [], _)", "([] | [true, *_], _)", "_"])
    check("(Array[Bool, 1], Bool)", ["([true, *_] | [*_, false], _)"])

    # At most two explicit cells per sequence. Beyond length four, the
    # longest possible prefixes and suffixes are disjoint, and exact
    # patterns have expired. All later shapes have a representative here.
    flags = ("false", "true")
    rng = random.Random(431)

    def accepts(pattern, values):
        return all(p == "_" or p == v for p, v in zip(pattern, values))

    for typ, lengths in (("List[Bool]", range(6)), ("Array[Bool, 1]", [1]),
                         ("Array[Bool, 2]", [2]), ("Array[Bool, 3]", [3])):
        sequences = {xs for length in lengths for xs in itertools.product(flags, repeat=length)}
        domain = set(itertools.product(sequences, flags))
        patterns = {}
        for n in range(3):
            for cells in itertools.product((*flags, "_"), repeat=n):
                if n in lengths:
                    patterns["[" + ", ".join(cells) + "]"] = {
                        xs for xs in sequences if len(xs) == n and accepts(cells, xs)}
                if n > max(lengths):
                    continue
                for gap in range(n + 1):
                    prefix, suffix = cells[:gap], cells[gap:]
                    patterns["[" + ", ".join((*prefix, "*_", *suffix)) + "]"] = {
                        xs for xs in sequences if len(xs) >= n and accepts(prefix, xs)
                        and accepts(suffix, xs[len(xs) - len(suffix):])}

        subject = f"({typ}, Bool)"
        for trial in range(150):
            seen, prior, arms = set(), {}, []
            for i in range(rng.randint(2, 8)):
                first, second = rng.sample(list(patterns), 2)
                cell = first
                matched = patterns[first].copy()
                if patterns[second] - matched:
                    cell += " | " + second
                    matched.update(patterns[second])
                flag = rng.choice((*flags, "_"))
                covered = set(itertools.product(matched, flags if flag == "_" else [flag]))
                guard = rng.randrange(5) == 0
                arms.append(f"({cell}, {flag})" + (" if false" if guard else ""))
                if covered <= seen:
                    msg = check(subject, arms, "E_PATTERN")
                    sites = [int(x) for x in re.findall(r"main\.lsyn:(\d+):", msg)]
                    assert sites[0] == 3 + 2 * i, (arms, msg)
                    assert sites[1:] == sorted(set(sites[1:])), (arms, msg)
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

    src.write_text("""function capture(xs: List[Int]) -> Int:
    return match xs:
        case []:
            -1
        case [0, *tail] | [*tail, 0]:
            match tail:
                case []:
                    0
                case [value, *_]:
                    value
        case [_, *_]:
            99

function borrowed(xs: Array[Int, 3]) -> Int:
    match xs:
        case [0, *rest] | [_, _, *rest]:
            return match rest:
                case [v] | [v, _]:
                    v

function exact_pair(items: Array[Result[Int, Bool], 2]) -> Int:
    match items:
        case [Ok(a), *gap, Ok(b)]:
            return match gap:
                case []:
                    a + b
        case [Err(_), *_, Ok(value)] | [Ok(value), *_, Err(_)]:
            return value
        case [*_, Err(_), Err(_)]:
            return 0

function exact_one(items: List[Result[Int, Bool]]) -> Int:
    match items:
        case [Ok(value)]:
            return value
        case pending:
            ignore pending
            return 0

function produce(inout calls: Int) -> Result[Int, Bool]:
    calls += 1
    return Err(false)

function evaluate_once(inout calls: Int) -> Int:
    return match produce(inout calls):
        case Ok(_) | Err(_):
            7

function discard_pair(items: Array[Result[Int, Int], 2]) -> Int:
    return match items:
        case [Err(_) | Ok(_), Ok(_) | Err(_)]:
            7

function extract(items: Array[Result[Int, Int], 2]) -> Int:
    return match items:
        case [Ok(_) | Err(_), Ok(x) | Err(x)]:
            x

function partial(items: Array[Result[Int, Int], 2]) -> Int:
    return match items:
        case [Ok(_) | Err(_), Ok(1) | Err(_)]:
            1
        case [Ok(_) | Err(_), Ok(_)]:
            0

function correlated(items: Array[Result[Bool, Bool], 2]) -> Int:
    return match items:
        case [Err(_), Ok(_) | Err(_)]:
            -1
        case [Ok(true), Err(_)]:
            1
        case [Ok(false), Err(_)]:
            2
        case [*_]:
            0

function endpoints(items: Array[Result[Int, Bool], 4]) -> Int:
    return match items:
        case [Ok(_), Err(_), Ok(_) | Err(_), Ok(_)]:
            -1
        case [Ok(_), Ok(_), Err(_), Ok(_)]:
            -2
        case [Ok(first), *_, Ok(last)]:
            first + last
        case other:
            ignore other
            0

struct Receipt:
    status: Result[Int, Bool]
    count: Int

function read_receipt(item: Receipt) -> Int:
    return match item:
        case Receipt(status = Err(_), *_):
            -1
        case Receipt(count = n, *_):
            n

enum Job:
    Ready(status: Result[Int, Bool], count: Int)
    Waiting

function read_job(item: Job) -> Int:
    return match item:
        case Job.Ready(Err(_), *_):
            -1
        case Job.Ready(count = n, *_):
            n
        case Job.Waiting:
            0

@test
function alternatives():
    var calls = 0
    assert evaluate_once(inout calls) == 7
    assert calls == 1
    assert discard_pair(Array(Ok(3), Err(4))) == 7
    assert discard_pair(Array(Err(3), Ok(4))) == 7
    assert extract(Array(Ok(3), Ok(4))) == 4
    assert extract(Array(Err(3), Err(5))) == 5
    assert partial(Array(Err(3), Ok(1))) == 1
    assert partial(Array(Ok(3), Ok(2))) == 0
    assert partial(Array(Ok(3), Err(2))) == 1
    assert correlated(Array(Err(true), Ok(true))) == -1
    assert correlated(Array(Ok(true), Err(false))) == 1
    assert correlated(Array(Ok(false), Err(true))) == 2
    assert correlated(Array(Ok(false), Ok(false))) == 0
    assert endpoints(Array(Ok(3), Ok(9), Ok(5), Ok(7))) == 10
    assert endpoints(Array(Ok(3), Err(true), Ok(5), Ok(7))) == -1
    assert endpoints(Array(Ok(3), Ok(9), Err(false), Ok(7))) == -2
    assert endpoints(Array(Ok(3), Err(true), Err(false), Ok(7))) == -1
    assert endpoints(Array(Err(true), Ok(9), Ok(5), Ok(7))) == 0
    assert read_receipt(Receipt(Ok(1), 9)) == 9
    assert read_receipt(Receipt(Err(false), 9)) == -1
    assert read_job(Job.Ready(Ok(1), 7)) == 7
    assert read_job(Job.Ready(Err(true), 7)) == -1
    assert read_job(Job.Waiting) == 0
    assert exact_pair(Array(Ok(3), Ok(7))) == 10
    assert exact_pair(Array(Err(false), Ok(7))) == 7
    assert exact_pair(Array(Ok(3), Err(true))) == 3
    assert exact_pair(Array(Err(false), Err(true))) == 0
    assert exact_one([Ok(5)]) == 5
    assert exact_one([Ok(5), Err(true)]) == 0
    assert capture([]) == -1
    assert capture([0]) == 0
    assert capture([1, 2, 0]) == 1
    assert capture([0, 7, 0]) == 7
    assert capture([1, 2]) == 99
    assert borrowed(Array(0, 7, 9)) == 7
    assert borrowed(Array(1, 7, 9)) == 9
""")
    for mode in ("--both", "--aot"):
        result = subprocess.run([cli, "test", mode, src], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and "1 passed" in result.stdout, result

    # Distinct exact lengths cannot overlap. Include the two boundary
    # shapes where the rest is empty or consumes additional elements.
    lengths = ["[" + ", ".join(["_"] * n) + "]" for n in range(512)]
    longer = "[" + "_, " * 512 + "*_]"
    check("List[Bool]", lengths + ["_"])
    check("List[Bool]", lengths + [longer])
    msg = check("List[Bool]", lengths[:17] + lengths[18:] + [longer], "E_MATCH")
    assert lengths[17] in msg, msg
    msg = check("List[Bool]", lengths + [lengths[307], "_"], "E_PATTERN")
    assert re.findall(r"main\.lsyn:(\d+):", msg) == ["1027", "617"], msg

    # Merge exact, variable, guarded and alternative rows in source order.
    arms = ["[]", "[true, *_]", "[false] if false", "[false, _] | [false]"]
    msg = check("List[Bool]", arms + ["[_]", "_"], "E_PATTERN")
    assert re.findall(r"main\.lsyn:(\d+):", msg) == ["11", "5", "9"], msg
    check("(List[Bool], Bool)", ["([_], false)", "([_, *_], true)", "([_, _, *_], false)", "([], _)"])
    check("(List[Bool], Bool)", ["([_], false)", "([_, _, *_], _)", "([], _)"], "E_MATCH")

    # Equal lengths alone cannot distinguish these rows. The literal
    # position can be inside another list, a variant or a suffix.
    for subject, template in [
        ("List[Int]", "[@]"),
        ("List[Int]", "[@, *_]"),
        ("List[Int]", "[*_, @]"),
        ("Array[Int, 3]", "[*_, @]"),
        ("Option[List[Int]]", "Some([_, @, *_])"),
        ("List[List[Int]]", "[[*_, @], *_]"),
    ]:
        arms = [template.replace("@", str(i)) for i in range(512)]
        check(subject, arms + ["_"])
        msg = check(subject, arms + [arms[319], "_"], "E_PATTERN")
        assert re.findall(r"main\.lsyn:(\d+):", msg) == ["1027", "641"], msg

    # End-relative positions must survive changes of prefix length.
    msg = check("List[Int]", ["[*_, 3]", "[0, *_, 3]", "_"], "E_PATTERN")
    assert re.findall(r"main\.lsyn:(\d+):", msg) == ["5", "3"], msg
    check("List[Int]", ["[1, *_]", "[*_, 1]", "_"])
    check("List[Int]", ["[0, *_, 1]", "[0]", "[0, 2]", "_"])
    check("List[Int]", ["[1, 2]", "[1, *_, 2]", "_"])
    check("Array[Int, 2]", ["[1, *_]", "[*_, 1]", "_"])
    check("List[Int]", ["[*_, 2] | [3, *_]", "[3, 0]", "_"], "E_PATTERN")
    # Cross-check the literal index with all 341 lists of length 0..4.
    # No row constrains more than two elements, so longer lists have
    # the same observable ends as a list of length four.
    digits = "0123"
    domain = {xs for length in range(5) for xs in itertools.product(digits, repeat=length)}
    indexed = {}
    for n in range(3):
        for cells in itertools.product((*digits, "_"), repeat=n):
            indexed["[" + ", ".join(cells) + "]"] = {
                xs for xs in domain if len(xs) == n and accepts(cells, xs)}
            for gap in range(n + 1):
                prefix, suffix = cells[:gap], cells[gap:]
                indexed["[" + ", ".join((*prefix, "*_", *suffix)) + "]"] = {
                    xs for xs in domain if len(xs) >= n and accepts(prefix, xs)
                    and accepts(suffix, xs[len(xs) - len(suffix):])}
    rng = random.Random(434)
    for trial in range(300):
        seen, prior, arms = set(), {}, []
        order = rng.sample(list(indexed), rng.randint(4, 15))
        if trial % 2:
            order.append("[*_]")
        for i, cell in enumerate(order):
            guard = rng.randrange(6) == 0
            arms.append(cell + (" if false" if guard else ""))
            covered = indexed[cell]
            if covered <= seen:
                msg = check("List[UInt[2]]", arms, "E_PATTERN")
                sites = [int(x) for x in re.findall(r"main\.lsyn:(\d+):", msg)]
                assert sites[0] == 3 + 2 * i, (arms, msg)
                assert covered <= set().union(*(prior[line] for line in sites[1:])), (arms, msg)
                break
            if not guard:
                prior[3 + 2 * i] = covered
                seen.update(covered)
        else:
            check("List[UInt[2]]", arms, None if seen == domain else "E_MATCH")
