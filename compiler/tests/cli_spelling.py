"""Check both the typo diagnostic and the program after following its hint."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    src = root / "main.lsyn"
    (root / "weather.lsyn").write_text("""module weather
public function frost_days(n: Int) -> Int:
    return n
function frost_date(n: Int) -> Int:
    return n
public function freeze(n: Int) -> Int:
    return n
public function breeze(n: Int) -> Int:
    return n
""")

    def check(code, error="E_NAME", mark=None):
        src.write_text(code + "\n")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=10)
        if not error:
            assert p.returncode == 0, (code, p)
            return
        assert p.returncode == 1 and p.stderr.startswith(f"error[{error}]"), (code, p)
        assert "main.lsyn:" in p.stderr, p
        if mark:
            before, token, _ = code.rpartition(mark)
            line = before.count("\n") + 1
            prefix = before.rsplit("\n", 1)[-1]
            column = len(prefix.encode("utf-8")) + 1
            assert token and f"main.lsyn:{line}:{column}\n" in p.stderr, p.stderr
            # Source columns are byte offsets. These samples contain only
            # single-cell characters, including multibyte Cyrillic letters.
            marker = p.stderr.splitlines()[3].split("| ", 1)[1]
            assert marker == " " * len(prefix) + "^" * len(token), p.stderr
        return p.stderr.splitlines()[0]

    def repair(code, bad, good, error="E_NAME"):
        message = check(code, error, bad)
        assert message.endswith(f"Did you mean '{good}'?"), message
        before, _, after = code.rpartition(bad)
        check(before + good + after, None)

    for typo in ("coutn", "coun", "coount", "cound"):
        repair('val count = 2\nconsole.write_line(f"{' + typo + '}")?', typo, "count")
    repair("function twice(value: Int) -> Int:\n    return vaule * 2", "vaule", "value")
    repair("function twice(n: Int) -> Int:\n    return n + n\nassert twcie(1) == 2", "twcie", "twice")
    repair("from weather import frost_days\nassert frost_dayz(1) == 1", "frost_dayz", "frost_days")
    repair("from weather import frost_days as count\nassert coutn(1) == 1", "coutn", "count")
    repair("import weather as w\nassert w.frost_dayz(1) == 1", "frost_dayz", "frost_days", "E_IMPORT")
    repair("from weather import frost_dayz", "frost_dayz", "frost_days", "E_IMPORT")
    for code in (
        "val count = 2\nval court = 3\nassert coult == 3",
        "val x = 1\nassert y == 1",
        "if true:\n    val count = 1\nassert coutn == 1",
        "assert coutn == 1\nval count = 1",
        "from weather import frost_days as count\nassert frost_dayz(1) == 1",
        "import weather\nassert frost_dayz(1) == 1",
    ):
        assert "Did you mean" not in check(code), code
    for name in ("frost_datx", "treeze"):
        for code in (f"from weather import {name}", f"import weather\nassert weather.{name}(1) == 1"):
            assert "Did you mean" not in check(code, "E_IMPORT"), code
    assert "Did you mean" not in check("from weather import frost_date", "E_VISIBILITY")

    # An unused value is normally absent from the compiled cell parameters.
    # A rejected expression cannot change the committed REPL state.
    for flags in ([], ["--jit"]):
        session = "val count = 2\ncoutn\ncount\nval court = 3\ncoult\n:drop count\ncoutn\n:quit\n"
        result = subprocess.run([cli, "repl", *flags], input=session, cwd=root,
                                capture_output=True, text=True, timeout=15)
        errors = [line for line in result.stderr.splitlines() if line.startswith("error[")]
        assert len(errors) == 3 and all("E_NAME" in line for line in errors), result
        assert errors[0].endswith("Did you mean 'count'?"), result
        assert all("Did you mean" not in line for line in errors[1:]), result
        assert result.stdout == "2\n", result

        # Help uses visible candidates and never executes the receiver.
        (root / "cards.lsyn").write_text("""module cards
public struct Card:
    label: Text
    module secret: Text
public function card() -> Card:
    return Card("visible", "hidden")
""")
        prelude = """from std import reader
from std.reader import Lookahead as Ahead
from std.json import UNLIMITED
from cards import card
var data = [1]
val scale = 2
val scare = 3
val sample = card()
"""
        repairs = [
            ("UNLIMTED", "UNLIMITED"), ("Optoin", "Option"), ("List.apend", "append"), ("Lsit.get", "List"),
            ("Ahaed.read_run", "Ahead"), ("reader.Lookahead.read_rnu", "read_run"),
            ("Ahead.read_whlie", "read_while"), ("reader.GroupError.Limt", "Limit"),
            ("data.apend", "append"), ("[1].apend", "append"),
            ('"text".scalar_lenght', "scalar_length"), ("sample.lable", "label"),
            ('record(title = "Hi").titl', "title"), ("data.remove_at(0).try_ass", "try_as"),
        ]
        silent = ["scaee", "List.at", "List.to_string", "Lsit.apend", "Int.to_te_bytes",
                  "Some(1).transpos", "sample.secert", "reader.Lookahead.iteem"]
        commands = [bad for bad, _ in repairs] + silent
        session = prelude + "".join(f":help {name}\n" for name in commands) + "data\n:quit\n"
        result = subprocess.run([cli, "repl", *flags], input=session, cwd=root,
                                capture_output=True, text=True, timeout=15)
        errors = [line for line in result.stderr.splitlines() if line.startswith("error[")]
        assert result.returncode == 1 and result.stdout == "[1]\n", result
        assert len(errors) == len(commands) and all("E_NAME" in line for line in errors), result
        for line, (_, good) in zip(errors, repairs):
            assert line.endswith(f"Did you mean '{good}'?"), line
        assert all("Did you mean" not in line for line in errors[len(repairs):]), result
        assert "secret" not in result.stderr, result

        fixed = ["UNLIMITED", "Option", "List.append", "List.get", "Ahead.read_run", "reader.Lookahead.read_run",
                 "Ahead.read_while", "reader.GroupError.Limit", "data.append", "[1].append",
                 '"text".scalar_length', "sample.label", 'record(title = "Hi").title',
                 "data.remove_at(0).try_as"]
        session = prelude + "".join(f":help {name}\n" for name in fixed) + "data\n:quit\n"
        result = subprocess.run([cli, "repl", *flags], input=session, cwd=root,
                                capture_output=True, text=True, timeout=15)
        assert not result.returncode and not result.stderr and result.stdout.endswith("[1]\n"), result

        # Match the original binding site, including tuple elements and generic
        # aliases. A same-named parameter in a function is not a saved value.
        session = """\
val (saved, other) = (7, 9)
val other = 14
other = 10
other
:drop other
var other = 11
var other = 15
other
other = 16
other
saved
function identity[T](x: T) -> T:
    return x

val generic = identity
val generic = 2
generic(42)
function bad(saved: Int) -> Int:
    val saved = 1
    return saved

function update(saved: Int):
    saved = 5

"""
        result = subprocess.run([cli, "repl", *flags], input=session, cwd=root,
                                capture_output=True, text=True, timeout=15)
        assert result.returncode == 1 and result.stderr.count("error[") == 6, result
        hints = [line for line in result.stderr.splitlines() if line.startswith("  hint:")]
        assert len(hints) == 4, result
        assert all("':replace other = ...'" in hint for hint in hints[:2]), result
        assert "'other = ...'" in hints[2] and "same type" in hints[2], result
        assert "':replace generic = ...'" in hints[3], result
        assert result.stdout == "9\n11\n16\n7\n42\n", result

        # Exercise the suggested repairs in the same session. A failed
        # replacement, including an Err propagated by ?, keeps the old value.
        session = """from std import list, numbers
val plain = numbers.parse_int("2")
val plain = numbers.parse_int("2")?
:replace plain = numbers.parse_int("x")
:replace plain = numbers.parse_int("x")?
plain
val batch = list.map(["x", "2"], numbers.parse_int)
from std import result
val (items, issues) = list.map(["x", "2"], numbers.parse_int) |> result.partition
items
issues.length()
val batch = Array(numbers.parse_int("3"), numbers.parse_int("x"))
val (more, bad) = Array(numbers.parse_int("3"), numbers.parse_int("x")) |> result.partition
more
bad.length()
val boxed = Some(numbers.parse_int("2"))
val boxed = Some(numbers.parse_int("2")).transpose()?
boxed
function optional() -> Option[Result[Int, Text]]:
    return None

val absent = optional().transpose()?
absent
:replace boxed = Some(numbers.parse_int("x")).transpose()?
boxed
val nested: Result[Result[Int, Text], Text] = Ok(Ok(3))
val mixed: List[Result[Int, Result[Int, Text]]] = [Ok(1)]
val pair = (1, numbers.parse_int("4"))
val empty: List[Result[Int, Text]] = []
:quit
"""
        result = subprocess.run([cli, "repl", *flags], input=session, cwd=root,
                                capture_output=True, text=True, timeout=15)
        errors = [line for line in result.stderr.splitlines() if line.startswith("error[")]
        assert result.returncode == 1 and len(errors) == 11, result
        assert "<replacement>" not in result.stderr and "<repl:4>:1:10" in result.stderr, result
        propagated = [message for message in errors if "E_REPL_RESULT" in message]
        assert len(propagated) == 2 and all("InvalidSyntax" in message for message in propagated), result
        errors = [message for message in errors if "E_REPL_STATE" in message]
        assert len(errors) == 9, result
        assert all("Use '?'" in message and "match" in message for message in errors[:2]), result
        for index in (2, 3, 8):
            assert "from std import result" in errors[index] and "|> result.partition" in errors[index], result
        assert ".transpose()?" in errors[4] and "keep None" in errors[4], result
        for message in errors[5:8]:
            assert "nested Results" in message and "partition" not in message and "?" not in message, result
        some = "Option[Int].Some(value = 2)"
        assert result.stdout.splitlines() == ["2", "[2]", "1", "[3]", "1", some, "Option[Int].None", some], result

    # A file is independent of the REPL, even for an identical diagnostic.
    src.write_text("val saved = 1\nval saved = 2\n")
    result = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=15)
    assert result.returncode == 1 and "previous binding" in result.stderr, result
    assert ":drop" not in result.stderr, result

    area = "function area(width: Int, height: Int) -> Int:\n    return width * height\n"
    repair(area + "assert area(width = 3, heigth = 4) == 12", "heigth", "height", "E_ARGUMENT")
    score = "function score(count: Int = 0, court: Int = 0) -> Int:\n    return count + court\n"
    for args in ("1, coult = 2", "count = 1, coult = 2", "coult = 2, count = 1"):
        repair(score + f"assert score({args}) == 3", "coult", "court", "E_ARGUMENT")
    for args in ("coult = 2", "1, coutn = 2", "coutn = 2, count = 1"):
        assert "Did you mean" not in check(score + f"assert score({args}) == 2", "E_ARGUMENT")

    box = "struct Box:\n    var height: Int\n    width: Int\n"
    repair(box + "var box = Box(heigth = 1, width = 2)", "heigth", "height", "E_ARGUMENT")
    box += "var box = Box(1, 2)\n"
    repair(box + "assert box.heigth == 1", "heigth", "height", "E_FIELD")
    repair(box + "box.heigth = 3", "heigth", "height", "E_FIELD")
    assert "Did you mean" not in check(box + "box.widht = 3", "E_FIELD")

    (root / "model.lsyn").write_text("""module model
public struct Card:
    module secret: Int
    total: Int
""")
    card = "from model import Card\n"
    assert "secret" not in check(card + "val c = Card(secre = 1, total = 2)", "E_ARGUMENT")
    probe = card + "function probe(card: Card) -> Int:\n    return card."
    assert "secret" not in check(probe + "secre", "E_FIELD")
    repair(probe + "toatl", "toatl", "total", "E_FIELD")

    method = """struct Point:
    x: Int
extend Point:
    function shift(self: Self, offset: Int = 1) -> Self:
        return Point(self.x + offset)
val p = Point(1)
"""
    repair(method + "assert p.shift(ofsset = 2).x == 3", "ofsset", "offset", "E_ARGUMENT")
    assert "Did you mean" not in check(method + "assert p.shift(slef = p).x == 2", "E_ARGUMENT")

    # Missing arguments are listed in declaration order. No hidden receiver,
    # compiler method symbol, optional parameter or module-only name.
    def missing(code, expected):
        message = check(code, "E_ARGUMENT")
        assert message.endswith(expected), message

    missing(area + "assert area() == 0", "missing required parameters 'width', 'height' of 'area'")
    shift = method.replace("offset: Int = 1", "offset: Int, factor: Int, scale: Int = 1")
    missing(shift + "val q = p.shift()", "missing required parameters 'offset', 'factor' of 'shift'")
    missing(shift + "val q = p.shift(factor = 2)", "missing required parameter 'offset' of 'shift'")
    missing(box + "val b = Box()", "missing required fields 'height', 'width' of 'Box'")
    event = "enum Event:\n    Click(left: Int, top: Int, key: Int)\n    Ignore\n"
    missing(event + "val e = Event.Click(key = 1)", "missing required fields 'left', 'top' of 'Event.Click'")
    missing("val x: Option[Int] = Some()", "missing required field 'value' of 'Some'")
    missing("val x: Result[Int, Bool] = Err()", "missing required field 'error' of 'Err'")
    local = "struct Local:\n    module secret: Int\n    total: Int = 0\n"
    missing(local + "val item = Local()", "missing required field 'secret' of 'Local'")
    nested = card + "struct Holder:\n    card: Card\nval h = Holder(Card(total = 3))"
    msg = check(nested, "E_ARGUMENT")
    assert "module-only" in msg and "secret" not in msg, msg
    msg = check(card + "val c = Card(1, 2)", "E_VISIBILITY")
    assert "positional argument 1" in msg and "secret" not in msg, msg
    for args in ("", "total = 1"):
        msg = check(card + f"val c = Card({args})", "E_ARGUMENT")
        assert "module-only" in msg and "secret" not in msg, msg
    msg = check(card + "ignore Card.try_create(total = 3)", "E_ARGUMENT")
    assert "module-only" in msg and "secret" not in msg, msg
    (root / "model.lsyn").write_text("""module model
public struct Card:
    module secret: Int = 42
    total: Int
""")
    missing(card + "val c = Card()", "missing required field 'total' of 'Card'")
    check(card + "val c = Card(total = 3)", None)
    wide = "function many(" + ", ".join(f"arg{i}: Int" for i in range(12)) + ") -> Int:\n    return arg0\n"
    missing(wide + "val n = many(1, arg4 = 4)", "missing required parameters 'arg1', 'arg2', 'arg3', 'arg5' and 6 more of 'many'")

    # The first surplus expression is the primary span, even across lines.
    def excess(code, expected):
        message = check(code, "E_ARGUMENT", "300")
        assert message.endswith(expected), message

    excess(area + "assert area(1, 2, 300, 400) == 2", "'area' accepts at most 2 arguments, got 4")
    excess(score + "val n = score(1, 2,\n    300)", "'score' accepts at most 2 arguments, got 3")
    excess("function zero() -> Int:\n    return 0\nval n = zero(300)", "'zero' accepts no arguments, got 1")
    excess(box + "val b = Box(1, 2, 300)", "'Box' accepts at most 2 arguments, got 3")
    excess(event + "val e = Event.Click(1, 2, 3, 300)", "'Event.Click' accepts at most 3 arguments, got 4")
    excess(method + "val q = p.shift(1, 300)", "'shift' accepts at most 1 argument, got 2")
    consume = """struct Pack:
    value: Int
extend Pack:
    function unpack(take self: Self) -> Int:
        return self.value
val pack = Pack(1)
"""
    excess(consume + "val n = Pack.unpack(take pack, 300)", "'unpack' accepts at most 1 argument, got 2")
    indirect = "val inc: (Int) -> Int effects [] = x => x + 1\n"
    excess(indirect + "val n = inc(1, 300)", "function value expects 1 argument, got 2")
    missing(indirect + "val n = inc()", "function value expects 1 argument, got 0")
    excess('ignore process.capture("app", [], 10, b"", 1024, 300)', "'process.capture' accepts at most 5 arguments, got 6")
    excess('ignore process.pipeline([], 10, b"", 1024, 300)', "'process.pipeline' accepts at most 4 arguments, got 5")
    for args, label, expected in (
        ("width = 1, 2, 300", "2", "positional argument follows a named argument"),
        ("1, 2, widht = 3", "widht", "unknown parameter or field 'widht'"),
        ("1, 2, width = 3", "width", "'width' supplied twice"),
        ("width = 1, height = 2, extra = 3", "extra", "unknown parameter or field 'extra'"),
        ("1, 2, 300, width = 4", "300", "'area' accepts at most 2 arguments, got 4"),
    ):
        message = check(area + f"val n = area({args})", "E_ARGUMENT", label)
        assert message.endswith(expected), message

    # Keep the identifier span separate from the entire call, including its
    # receiver, punctuation, type arguments and possibly multiline arguments.
    repair('assert "ёж".trim().starts_wiht("ё")', "starts_wiht", "starts_with")
    repair('val s = "ёж"\nassert s.starts_wiht(\n    "ё"\n)', "starts_wiht", "starts_with")
    repair('assert "ёж".trim().encode_utf8().byte_lenght() == 4', "byte_lenght", "byte_length")
    repair('const X = "ёж".tirm()', "tirm", "trim")
    repair('val bytes = "a".encode_utf8()\nignore bytes.read_le_atx::[UInt[8]](0)', "read_le_atx", "read_le_at")
    repair('ignore "a".encode_utf8().read_le_atx::[UInt[8]](0)', "read_le_atx", "read_le_at")
    repair('function twice(n: Int) -> Int:\n    return n + n\nval n = 1 |> twcie(it)', "twcie", "twice")
    repair('import weather as w\nval n = 1 |> w.frost_dayz', "frost_dayz", "frost_days", "E_IMPORT")
    repair('import weather as w\nconst X = w.frost_dayz(1)', "frost_dayz", "frost_days", "E_IMPORT")
    repair('function same[T](x: T) -> T:\n    return x\nval n = smae::[Int](12)', "smae", "same")
    repair('val s = f"ёж {[1].lenght()}"', "lenght", "length")
    repair("val xs = [1]\nignore xs\n    .lenght()", "lenght", "length")
    repair("val xs = [1]\nignore xs.\n    lenght()", "lenght", "length")
    repair(box + "var xs = [box]\nxs[0].heigth = 12", "heigth", "height", "E_FIELD")
    check("val xs = [1]\nignore xs.length(1, 2)", "E_ARGUMENT", "xs.length(1, 2)")
    # Lookup of the module export happens before the final associated call.
    (root / "units.lsyn").write_text("module units\npublic struct Meter:\n    value: Int\n")
    for expression in ("u.Mteer(1)", "u.Mteer.try_create(1)", "1 |> u.Mteer.try_create",
                       "1 |> u . Mteer . try_create(it)", "u.Mteer.value"):
        check("import units as u\nignore " + expression, "E_IMPORT", "Mteer")
    check("import units as u\nignore u.Meter.try_cretae(1)", "E_NAME", "try_cretae")
