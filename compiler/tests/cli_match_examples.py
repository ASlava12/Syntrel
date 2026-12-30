"""Reparse each suggested case and check that it covers a real gap."""
import itertools
import random
import re
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "main.lsyn"

    def check(code, error=None):
        src.write_text(code)
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=10)
        assert p.returncode == int(error is not None), (code, p)
        if error:
            assert f"error[{error}]" in p.stderr, (code, p)
        return p.stderr

    def program(subject, arms, statement=False):
        head = "match" if statement else "return match"
        body = "return 1" if statement else "1"
        return f"function read(input: {subject}) -> Int:\n    {head} input:\n" + "".join(
            f"        case {pattern}:\n            {body}\n" for pattern in arms)

    def verify(subject, arms, example, *, complete=True, statement=False):
        message = check(program(subject, arms, statement), "E_RETURN" if statement else "E_MATCH")
        assert "pattern: " + example + ")" in message or "coverage of pattern " + example + "\n" in message, message
        if statement:
            assert "main.lsyn:2:5" in message, message
        # The suggested pattern must be reachable and well typed. Some
        # domains have more gaps and still require a trailing catch-all.
        check(program(subject, arms + [example] + ([] if complete else ["_"]), statement))

    # Projected columns are ordered by discovery, not array index.
    # Reparse a witness for both a nonempty suffix and an all-Ok prefix.
    subject = "Array[Result[Bool, Bool], 3]"
    base = ["[Err(_), Ok(_) | Err(_), Ok(_) | Err(_)]", "[Ok(_), Err(_), Ok(_) | Err(_)]"]
    for tag, other in (("Err", "Ok"), ("Ok", "Err")):
        arms = base + [f"[Ok(_), Ok(_), {other}(_)]", f"[Ok(_), Ok(true), {tag}(_)]",
                       f"[Ok(false), Ok(false), {tag}(_)]", f"[Ok(true), Ok(false), {tag}(true)]"]
        missing = f"[Ok(true), Ok(false), {tag}(false)]"
        verify(subject, arms, missing)
        if tag == "Err":
            msg = check(program(subject, arms + ["[*_]"]), "E_MUST_USE")
            assert "Check index 2." in msg and missing in msg, msg

    for statement in (False, True):
        verify("Result[Option[Bool], Text]", ["Ok(Some(true))", "Ok(None)", "Err(_)"],
               "Ok(Some(false))", statement=statement)
    verify("Option[Result[Bool, Text]]", ["Some(Ok(true))", "Some(Err(_))", "None"], "Some(Ok(false))")
    verify("(Result[Bool, Text], Option[Bool])",
           ["(Err(_), _)", "(Ok(false), _)", "(Ok(true), None)", "(Ok(true), Some(false))"],
           "(Ok(true), Some(true))")
    verify("Result[(Option[Bool], Bool), Text]",
           ["Err(_)", "Ok((None, _))", "Ok((Some(false), _))", "Ok((Some(true), false))"],
           "Ok((Some(true), true))")
    verify("Option[record(a: Bool, z: Bool)]",
           ["Some(record(z = true, a = _))", "Some(record(a = true, z = false))", "None"],
           "Some(record(a = false, z = false))")
    verify("Option[(Bool,)]", ["Some((true,))", "None"], "Some((false,))")
    verify("Option[Bool]", ["None | Some(true)", "Some(false) if false"], "Some(false)")
    verify("List[Option[Bool]]",
           ["[]", "[Some(true), *_]", "[None, *_]", "[Some(false)]", "[Some(false), None, *_]",
            "[Some(false), Some(false), *_]"], "[Some(false), Some(true)]", complete=False)
    verify("Option[Array[Bool, 100000]]", ["Some([true, *_])", "Some([false, *_, true])", "None"],
           "Some([false, *_, false])")
    verify("Option[Array[Bool, 100000]]", ["Some([*_, true])", "None"], "Some([*_, false])")
    verify("Option[Int[2]]", ["Some(0)", "Some(1)", "Some(-1)", "None"], "Some(-2)")
    verify("Option[Text]", ['Some("x")', "None"], 'Some("")', complete=False)
    verify("Option[Bytes]", ['Some(b"")', 'Some(b"0")', "None"], 'Some(b"1")', complete=False)
    verify("Option[Char]", ["Some('a')", "None"], "Some('b')", complete=False)

    # Exhaust every possible single hole. The fixed integer's default
    # specialization succeeds speculatively, even when both tags occur.
    for a, b in (("Bool", ["false", "true"]), ("UInt[1]", ["0", "1"])):
        cases = [f"Some(({x}, {y}))" for x, y in itertools.product(b, ["false", "true"])]
        for hole in cases:
            verify(f"Option[({a}, Bool)]", ["None"] + [p for p in reversed(cases) if p != hole], hole)
        check(program(f"Option[({a}, Bool)]", ["None"] + cases))

    # Compare diagnostics against explicit enumeration. A reported wildcard
    # must describe only uncovered pairs, including after default-column
    # backtracking and specialization of signed and unsigned 1-bit types.
    for typ, choices in (("Bool", ["false", "true"]), ("UInt[1]", ["0", "1"]), ("Int[1]", ["-1", "0"])):
        domain = set(itertools.product(choices, ["true", "false"]))
        patterns = {}
        for x, y in itertools.product(choices + ["_"], ["true", "false", "_"]):
            patterns[f"Some(({x}, {y}))"] = {(a, b) for a, b in domain if x in (a, "_") and y in (b, "_")}
        for count in (1, 2, 3):
            for chosen in itertools.combinations(patterns, count):
                seen = set()
                for item in chosen:
                    if patterns[item] <= seen:
                        break  # An unreachable arm would mask the coverage diagnostic.
                    seen.update(patterns[item])
                else:
                    code = program(f"Option[({typ}, Bool)]", ["None", *chosen])
                    if seen == domain:
                        check(code)
                    else:
                        msg = check(code, "E_MATCH")
                        pattern = msg.split("example pattern: ")[-1].splitlines()[0][:-1]
                        assert pattern in patterns and patterns[pattern].isdisjoint(seen), (code, msg)

    # Formatting a long pattern must not impose a new coverage limit or
    # produce a syntactically truncated suggestion.
    wide = "Option[(" + ", ".join(["Bool"] * 65) + ")]"
    suffix = ", _" * 64
    partial = ["None", f"Some((true{suffix}))"]
    msg = check(program(wide, partial), "E_MATCH")
    assert "variant 'Some'" in msg and "example pattern" not in msg, msg
    check(program(wide, partial + [f"Some((false{suffix}))"]))

    # Keep nested field locations in source order even when labels reorder
    # the payload. Apply each suggested edit to the reported span.
    point = """struct Point:
    left: Bool
    right: Bool

enum Event:
    Click(at: Point, key: Int)
    Ignore

"""
    def nested(fields):
        return point + program("Event", [f"Event.Click(key = _, at = Point({fields}))", "_"])

    def verify_mark(code, message, token, *, occurrence=0, note=0):
        line_no, column = [(int(r), int(c)) for r, c in re.findall(
            r"main\.lsyn:(\d+):(\d+)", message)][note]
        line = code.splitlines()[line_no - 1]
        assert column == [m.start()+1 for m in re.finditer(re.escape(token), line)][occurrence], message
        underlines = [line.split("|", 1)[1] for line in message.splitlines() if "| " in line and "^" in line]
        assert underlines[note].strip() == "^" * len(token), message

    for typo in ("rigth", "righ", "riight", "righv"):
        code = nested(f"{typo} = _, left = _")
        msg = check(code, "E_FIELD")
        assert "in Point. Did you mean 'right'?" in msg, msg
        verify_mark(code, msg, typo)
        check(code.replace(typo + " = ", "right = "))

    code = nested("right = _, right = _")
    msg = check(code, "E_PATTERN")
    assert "field 'right' matched twice in Point" in msg, msg
    verify_mark(code, msg, "right", occurrence=1)
    verify_mark(code, msg, "right", note=1)
    code = nested("right = _")
    msg = check(code, "E_PATTERN")
    assert "Missing field 'left'" in msg and "Add '*_'" in msg, msg
    verify_mark(code, msg, ")")
    check(nested("right = _, *_"))
    code = nested("right = 123, left = _")
    verify_mark(code, check(code, "E_TYPE"), "123")
    for fields in ("rigth = _, right = _", "right = _, rigth = _"):
        assert "Did you mean" not in check(nested(fields), "E_FIELD")
    ambiguous = program("Option[record(cat: Int, cut: Int)]", ["Some(record(cot = _, *_))", "_"])
    assert "Did you mean" not in check(ambiguous, "E_FIELD")
    record = program("Option[record(x: Int, y: Int)]", ["Some(record(y = _))", "_"])
    msg = check(record, "E_PATTERN")
    assert "Missing field 'x'" in msg, msg
    verify_mark(record, msg, ")")
    enum = point + program("Option[Event]", ["Some(Event.Click(at = _))", "_"])
    msg = check(enum, "E_PATTERN")
    assert "in Event.Click" in msg and "Missing field 'key'" in msg, msg
    verify_mark(enum, msg, ")")
    multi = nested("right = _").replace("right = _)", "\n            right = _,\n        )")
    verify_mark(multi, check(multi, "E_PATTERN"), ")")

    # Outside the declaring module a rest wildcard is valid, but private
    # names must not appear in missing-field or typo suggestions.
    (src.parent / "model.lsyn").write_text("""module model
public struct Card:
    module secret: Int
    total: Int
""")
    def card(fields):
        return "from model import Card\n" + program("Card", [f"Card({fields})"])
    msg = check(card("total = _"), "E_PATTERN")
    assert "secret" not in msg and "Add '*_'" in msg, msg
    assert "secret" not in check(card("secre = _, *_"), "E_FIELD")
    check(card("secret = _, *_"), "E_VISIBILITY")
    check(card("total = _, *_"))
    (src.parent / "pending.lsyn").write_text("""module pending
public struct Envelope:
    module hidden_status: Result[Int, Bool]
""")
    msg = check("from pending import Envelope\n" + program("Option[Envelope]", ["_"]), "E_MUST_USE")
    assert "hidden_status" not in msg and "Possible input pattern" not in msg, msg

    # Rest diagnostics must underline the actual marker, even inside a
    # nested pattern with a different rest at the same source line.
    for subject, arm, field in [
        ("record(done: Bool, status: Result[Int, Bool])", "record(done = _, *_)", "status"),
        ("Option[record(done: Bool, status: Result[Int, Bool])]", "Some(record(*_))", "status"),
    ]:
        code = program(subject, [arm])
        msg = check(code, "E_MUST_USE")
        assert f"field '{field}'" in msg, msg
        verify_mark(code, msg, "*_")

    event = """enum Job:
    Ready(status: Result[Int, Bool], count: Int)
    Waiting

"""
    code = event + program("Job", ["Job.Ready(count = _, *_)"])
    msg = check(code, "E_MUST_USE")
    assert "field 'status'" in msg, msg
    verify_mark(code, msg, "*_")

    for token in ("*_", "*tail", "*val tail"):
        code = program("Array[Result[Int, Bool], 5]", [f"[Ok(_), {token}, Err(_)]"])
        msg = check(code, "E_MUST_USE")
        assert "indices 1 through 3" in msg, msg
        verify_mark(code, msg, token)

    code = program("(List[Int], Array[Result[Int, Bool], 4])", ["([*_], [Ok(_), *_])"])
    msg = check(code, "E_MUST_USE")
    assert "indices 1 through 3" in msg, msg
    verify_mark(code, msg, "*_", occurrence=1)

    for private in (True, False):
        modifier = "module " if private else ""
        (src.parent / "pending.lsyn").write_text(f"""module pending
public struct Envelope:
    count: Int
    {modifier}hidden_status: Option[Result[Int, Bool]]
""")
        for body in (program("Envelope", ["Envelope(count = _, *_)"]),
                     "function read(take item: Envelope):\n    val Envelope(count = _, *_) = take item\n"):
            code = "from pending import Envelope\n" + body
            msg = check(code, "E_MUST_USE")
            verify_mark(code, msg, "*_")
            if private:
                assert "hidden_status" not in msg and "index" not in msg and "defining module" in msg, msg
            else:
                assert "field 'hidden_status'" in msg, msg

    # Width is not nesting. Test real coverage decisions on both sides
    # of the former column limit, including a branch after a long prefix.
    def wide(prefix, last, width=4096):
        return "[" + (prefix + ", ") * (width - 1) + last + "]"

    for width in (1023, 1024, 1025, 4096):
        subject = f"Array[Bool, {width}]"
        pair = [wide("_", "true", width), wide("_", "false", width)]
        check(program(subject, pair))
        check(program(subject, pair[:1]), "E_MATCH")
        msg = check(program(subject, pair + ["_"]), "E_PATTERN")
        assert "2 earlier cases together cover this pattern" in msg, msg
        check(program("List[Bool]", pair + ["_"]))

    # A missing Bool value can still be covered by an earlier wildcard
    # at that position. The remainder determines whether a gap exists.
    subject = "Array[Bool, 4096]"
    arms = [wide("false", "true"), wide("_", "false")]
    check(program(subject, arms), "E_MATCH")
    check(program(subject, arms + ["_"]))
    check(program(subject, arms + [wide("true", "false")]), "E_PATTERN")
    check(program("List[Int]", [wide("1", "2"), wide("1", "3"), "_"]))
    check(program("List[Option[Bool]]", [wide("None", "None"), wide("None", "Some(_)"), "_"]))
    check(program("List[Option[Bool]]", [wide("None", "None")] * 2), "E_PATTERN")

    nested_pair = [wide("Some(true)", last) for last in ("None", "Some(false)")]
    check(program("List[Option[Bool]]", nested_pair + ["_"]))
    check(program("Array[Option[Bool], 4096]", nested_pair), "E_MATCH")
    check(program("List[Option[Bool]]", [wide("Some(_)", "None"), nested_pair[0]]), "E_PATTERN")

    # Compare every ordered pair of patterns on two significant columns
    # against the four possible values, with a large gap between columns.
    bits = ("false", "true")
    domain = set(itertools.product(bits, repeat=2))
    patterns = {
        "[" + x + ", " + "_, " * 160 + y + "]":
        {(a, b) for a, b in domain if x in (a, "_") and y in (b, "_")}
        for x, y in itertools.product((*bits, "_"), repeat=2)
    }
    for (first, left), (second, right) in itertools.product(patterns.items(), repeat=2):
        expected = "E_PATTERN" if right <= left else None if left | right == domain else "E_MATCH"
        check(program("Array[Bool, 162]", [first, second]), expected)

    # Exercise the last position in real code, including native lowering.
    src.write_text(f"""function read(input: {subject}) -> Int:
    return match input:
        case {wide("_", "true")}:
            1
        case {wide("_", "false")}:
            2

@test
function last_cell():
    var items = array.fill(false, 4096)
    assert read(items) == 2
    items[4095] = true
    assert read(items) == 1
""")
    for mode in ("--both", "--aot"):
        result = subprocess.run([cli, "test", mode, src], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and "1 passed" in result.stdout, result

    # A rare long pattern must not force enumeration of every shorter
    # length when the active rows already cover all larger lengths.
    for rare in (wide("_", "true"), wide("_", "true, *_")):
        check(program("List[Bool]", [rare, "[]", "[_, *_]"]))
        check(program("List[Bool]", [rare, "[]", "[true, *_]", "[false, *_]"]))
        check(program("List[Bool]", [rare, "[]", "[_, *_]", "_"]), "E_PATTERN")
    # At length one, prefix and suffix can constrain the same position.
    # An exact row can also expire. Both cases need a length-two witness.
    verify("List[Bool]", ["[]", "[true, *_]", "[*_, false]"], "[false, true]", complete=False)
    verify("List[Bool]", ["[]", "[true]", "[false, *_]"], "[true, _]", complete=False)

    # Differential check. With up to two constrained cells per row the
    # longest possible prefix plus suffix is four. Longer lists have no
    # new overlaps, so lengths 0..5 cover the full domain of shapes.
    def accepts(pattern, values):
        return all(p == "_" or p == v for p, v in zip(pattern, values))

    lists = {xs for length in range(6) for xs in itertools.product(bits, repeat=length)}
    sequences = {}
    for length in range(3):
        for cells in itertools.product((*bits, "_"), repeat=length):
            sequences["[" + ", ".join(cells) + "]"] = {
                xs for xs in lists if len(xs) == length and accepts(cells, xs)}
            for gap in range(length + 1):
                prefix, suffix = cells[:gap], cells[gap:]
                sequences["[" + ", ".join((*prefix, "*_", *suffix)) + "]"] = {
                    xs for xs in lists if len(xs) >= length and accepts(prefix, xs)
                    and accepts(suffix, xs[len(xs) - len(suffix):])}

    rng = random.Random(422)
    for i in range(240):
        order = rng.sample(list(sequences), rng.randint(2, 8))
        if i % 2 == 0:
            order.append("[*_]")
        covered = set()
        for arm in order:
            if sequences[arm] <= covered:
                expected = "E_PATTERN"
                break
            covered.update(sequences[arm])
        else:
            expected = None if covered == lists else "E_MATCH"
        check(program("List[Bool]", order), expected)

    # Coverage must hold jointly with the columns after a sequence.
    correlation = ["([], _)", "([false, *_], false)", "([true, *_], true)"]
    verify("(List[Bool], Bool)", correlation, "([false], true)", complete=False)
    check(program("(List[Bool], Bool)", correlation +
                  ["([false, *_], true)", "([true, *_], false)"]))

    # At the minimum length a suffix may force the prefix test to
    # succeed. At longer lengths the same suffix is reachable.
    prefix = wide("_", "true, *_")
    opposite = wide("_", "false, *_")
    for fill in ("_", "true"):
        suffix = "[*_, false" + (", " + fill) * 4095 + "]"
        arms = [prefix, suffix, opposite]
        check(program("List[Bool]", arms + ["_"]))
        msg = check(program("List[Bool]", arms + [wide("_", "_, *_"), "_"]), "E_PATTERN")
        assert "2 earlier cases together cover this pattern" in msg, msg
    # A longer row cannot prove coverage before it starts matching.
    check(program("List[Bool]", ["[true, _, *_]", "[false, _, *_]", "[_, *_]", "[]"]))
    # The exact row expires, independently of the two ends.
    check(program("List[Bool]", [wide("_", "_"), "[*_, true]", "[*_, false]", "[]"]))

    # Unguarded scalar literals are indexed by their converted values.
    values = list(map(str, range(1024)))
    check(program("UInt[10]", values))
    check(program("UInt[10]", values[:-1]), "E_MATCH")
    msg = check(program("UInt[10]", values + ["_"]), "E_PATTERN")
    assert "1024 earlier cases" in msg, msg
    check(program("Int", ["511 if false", *values, "_"]))
    check(program("Int", [" | ".join(values), "_"]))
    check(program("Int", [" | ".join(values + ["500"]), "_"]), "E_PATTERN")
    msg = check(program("Int", [*values, "511 | 1023", "_"]), "E_PATTERN")
    assert "2 earlier cases" in msg, msg
    check(program("Text", [f'"ключ{n}"' for n in values] + ['""', "_"]))
    check(program("Bytes", ['b""', 'b"a"', 'b"a\\x00"', 'b"a\\x00b"', "_"]))
    for typ, forms in (("Int", ["0", "-0"]), ("UInt[10]", ["1_0", "0xA"]),
                       ("Text", ['"A"', '"a"', r'"\x61"']), ("Char", ["'я'", "'ё'", "'я'"])):
        msg = check(program(typ, forms + ["_"]), "E_PATTERN")
        assert f"main.lsyn:{2 * len(forms) + 1}:14" in msg, msg

    # The complete finite domain needs no fallback. Exercise dispatch to
    # the first, middle and last case under each execution backend.
    src.write_text("function select_code(x: UInt[10]) -> Int:\n    return match x:\n" +
                   "".join(f"        case {n}:\n            {1023 - n}\n" for n in range(1024)) +
                   """
@test
function select_boundaries():
    assert select_code(0) == 1023
    assert select_code(512) == 511
    assert select_code(1023) == 0
""")
    for mode in ("--both", "--aot"):
        result = subprocess.run([cli, "test", mode, src], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and "1 passed" in result.stdout, result

    # Columns ignored by every row do not branch. Their positions in
    # diagnostic examples must be preserved, including inside constructors.
    for width in (15, 30, 160, 161):
        subject = "(" + "Bool, " * (width - 1) + "Bool)"
        pair = ["(" + "_, " * (width - 1) + bit + ")" for bit in bits]
        check(program(subject, pair))
        check(program(subject, pair + ["_"]), "E_PATTERN")
        if width <= 30:
            verify(subject, pair[:1], pair[1])
    verify("Option[(Bool, Option[Bool], Bool, Bool)]",
           ["None", "Some((_, _, false, _))", "Some((_, _, true, false))"],
           "Some((_, _, true, true))")
    verify("List[Bool]", ["[]", "[_]", "[_, false, *_]"], "[_, true]", complete=False)
    verify("Option[record(a: Bool, b: Bool, c: Bool)]",
           ["None", "Some(record(c = false, b = _, a = _))"],
           "Some(record(a = _, b = _, c = true))")
