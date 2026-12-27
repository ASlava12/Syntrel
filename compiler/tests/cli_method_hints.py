"""Check library alternatives and spelling hints for unknown receiver methods."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "main.lsyn"

    def check(code, failed=True):
        src.write_text(code)
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=10)
        assert p.returncode == int(failed), (code, p)
        if failed:
            assert "error[E_NAME]" in p.stderr and "has no receiver method" in p.stderr, p
        return p.stderr.splitlines()[0] if failed else ""

    def repair(code, bad, good, add=""):
        message = check(code)
        if add:
            assert f"Add '{add}' and use {good}" in message, message
        else:
            assert f"Use {good}" in message and "Add '" not in message, message
        check((add + "\n" if add else "") + code.replace(bad, good), False)

    check("function probe(name: Text) -> Text:\n    return name.trim()\n", False)
    call = "name.lines()"
    probe = f"function probe(name: Text):\n    ignore {call}\n"
    repair(probe, call, "text.lines(name)", "from std import text")
    repair("from std import text as t\n" + probe, call, "t.lines(name)")
    repair("from std.text import lines as rows\n" + probe, call, "rows(name)")
    repair("from std import text\n" + probe.replace("name", "text"),
           "text.lines()", "std_text.lines(text)", "from std import text as std_text")
    repair("from std import numbers as text\n" + probe, call,
           "std_text.lines(name)", "from std import text as std_text")
    repair('const X = "ёж".startsWith("ё")\n', '"ёж".startsWith("ё")', '"ёж".starts_with("ё")')
    repair('from std import text as t\nconst X = " abc ".lines().next()\n',
           '" abc ".lines()', 't.lines(" abc ")')
    repair('const X = "--a".stripPrefix("--")\n', '"--a".stripPrefix("--")', '"--a".strip_prefix("--")')
    repair('const X = "ёж.log".stripSuffix(".log")\n', '"ёж.log".stripSuffix(".log")', '"ёж.log".strip_suffix(".log")')
    repair('const X = "ёж.log".endsWith(".log")\n', '"ёж.log".endsWith(".log")', '"ёж.log".ends_with(".log")')
    check('const X = "ёж.tar.gz".rsplit_once(".")\n', False)
    repair('from std import text as t\nconst X = "ёж.tar.gz".rsplit(".")\n',
           '"ёж.tar.gz".rsplit(".")', 't.rsplit("ёж.tar.gz", ".")')
    src.write_text('const X = "42".parse_int()\n')
    p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=10)
    assert p.returncode == 1 and "error[E_INFER]" in p.stderr and "parse_int::[UInt[64]]()" in p.stderr, p
    assert """Add 'from std import numbers' and use numbers.parse_int("42")""" in p.stderr, p
    check('const X = "42".parse_int::[UInt[64]]()\n', False)
    check('from std import numbers\nconst X = numbers.parse_int("42")\n', False)
    check('const X = b"abc".contains(b"b")\n', False)
    repair('ignore b"a:b".split(b":")\n', 'b"a:b".split(b":")', 'bytes.split(b"a:b", b":")',
           "from std import bytes")
    repair('from std.bytes import rsplit as parts\nignore b"a:b".rsplit(b":")\n',
           'b"a:b".rsplit(b":")', 'parts(b"a:b", b":")')
    repair('function first(bytes: Bytes):\n    ignore bytes.split(b":")\n',
           'bytes.split(b":")', 'std_bytes.split(bytes, b":")', "from std import bytes as std_bytes")
    repair("function has(items: List[Int]) -> Bool:\n    return items.contains(5)\n",
           "items.contains(5)", "list.contains(items, 5)", "from std import list")
    repair("from std import list as seq\nfunction locate(items: List[Int]) -> Option[UInt[64]]:\n    return items.indexOf(5)\n",
           "items.indexOf(5)", "seq.index_of(items, 5)")
    repair("function order(items: List[Int]) -> List[Int]:\n    return items.sorted()\n",
           "items.sorted()", "list.sorted(items)", "from std import list")

    for expr in ('"x".quote()', '"x".split()', '"x".split(42)', '"x".split(b"x")',
                 '"x".split(wrong = "a")', '"x".missing()',
                 'b"x".split("x")', 'b"x".trim()', 'true.trim()', '[1].trim()'):
        msg = check(f"const X = {expr}\n")
        assert ". Add " not in msg and ". Use " not in msg, msg
    assert "scalar_length()" in check('const X = "x".length()\n')
    assert "byte_length()" in check('const X = b"x".len()\n')
    assert "private-value" not in check('const DATA = "private-value"\nconst X = DATA.lines()\n')
    check('extend Text:\n    function trim(self: Self) -> Text:\n        return self\nconst X = "x".trim()\n', False)
    p = subprocess.run([cli, "repl"], capture_output=True, text=True, timeout=10,
                       input='from std import text as t\n"abc".lines()\nt.trim("abc")\n')
    assert p.returncode == 1 and 'Use t.lines("abc")' in p.stderr and p.stdout.strip() == '"abc"', p

    fold = """function combine(a: Int, b: Int) -> Int:
    return a + b
function total(items: List[Int]) -> Int:
    return items.fold(0, combine)
"""
    repair(fold, "items.fold(0, combine)", "list.fold(items, 0, combine)", "from std import list")

    for values in ('["1", "2"]', 'Array("1", "2")'):
        read = f'from std import numbers as n\nval xs = {values}\nignore xs.try_map(n.parse_int)\n'
        repair(read, "xs.try_map(n.parse_int)", "list.try_map(xs, n.parse_int)", "from std import list")
        repair("from std import list as seq\n" + read, "xs.try_map(n.parse_int)", "seq.try_map(xs, n.parse_int)")
    for values in ("[1, 2]", "Array(1, 2)"):
        collect = ("function keep(n: Int) -> Option[Int]:\n    return Some(n)\n"
                   f"val xs = {values}\nignore xs.filter_map(keep)\n")
        repair(collect, "xs.filter_map(keep)", "list.filter_map(xs, keep)", "from std import list")
    assert "list.map" not in check("val xs = Array(1, 2)\nignore xs.map(n => n + 1)\n")

    groups = 'val outcomes: List[Result[Int, Text]] = [Ok(2)]\nval groups = outcomes.partition()\n'
    repair(groups, "outcomes.partition()", "result.partition(outcomes)", "from std import result")
    repair("from std import result as r\n" + groups, "outcomes.partition()", "r.partition(outcomes)")
    assert "result.partition" not in check("val xs = [1]\nignore xs.partition()\n")

    for kind in ("Option[Int]", "Result[Int, Text]"):
        code = f"function read(item: {kind}) -> Int:\n    return item.unwrap_or(0)\n"
        repair(code, "item.unwrap_or(0)", "item.value_or(0)")

    for kind, field, hint, arms in (
        ("Option[Int]", "value", "Handle Some and None with match", ("Some(n)", "None")),
        ("Result[Int, Text]", "value", "Handle Ok and Err with match", ("Ok(n)", "Err(_)")),
        ("Result[Int, Text]", "error", "Handle Ok and Err with match", ("Ok(n)", "Err(_)")),
    ):
        head = f"function read(candidate: {kind}) -> Int:\n"
        src.write_text(head + f"    return candidate.{field}\n")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=10)
        assert p.returncode == 1 and "error[E_TYPE]" in p.stderr and hint in p.stderr, p
        if kind.startswith("Result"):
            assert (".err()" if field == "error" else ".ok()") in p.stderr, p
        assert hint in check(head + "    return candidate.unwrap()\n")
        check(head + f"""    match candidate:
        case {arms[0]}:
            return n
        case {arms[1]}:
            return 0
""", False)

    check("struct Box:\n    value: Int\nfunction read(box: Box) -> Int:\n    return box.value\n", False)
    check("extend[T] Option[T]:\n    function unwrap(self: Self) -> Int:\n        return 42\n"
          "function read(item: Option[Int]) -> Int:\n    return item.unwrap()\n", False)

    # An import in another source file is invisible to this caller.
    (src.parent / "lib.lsyn").write_text('module lib\nfrom std import text as t\n'
                                        'public function ok() -> Bool:\n    return t.starts_with("abc", "a")\n')
    repair('from lib import ok\nassert ok()\nignore "abc".lines()\n',
           '"abc".lines()', 'text.lines("abc")', "from std import text")
    long_prefix = "ё" * 1000
    msg = check(f'const X = "abc".startsWith("{long_prefix}")\n')
    assert '"abc".starts_with(prefix)' in msg and long_prefix not in msg, msg

    def typo(code, wrong, right):
        message = check(code)
        assert message.endswith(f"Did you mean '{right}'?"), (code, message)
        check(code.replace("." + wrong + "(", "." + right + "("), False)

    typo('assert " abc ".tirm() == "abc"\n', "tirm", "trim")
    typo('assert "abc".starts_wiht("a")\n', "starts_wiht", "starts_with")
    typo('assert "ёж".scalar_lenght() == 2\n', "scalar_lenght", "scalar_length")
    typo('assert [1, 2].lenght() == 2\n', "lenght", "length")
    typo('var xs = [1]\nxs.appned(2)\n', "appned", "append")
    typo('val n: Option[Int] = None\nassert n.value_orr(0) == 0\n', "value_orr", "value_or")
    assert "Did you mean" not in check("ignore [1].tirm()\n")
    assert "Did you mean" not in check("ignore Array(1, 2).appned(3)\n")

    box = """struct Box[T]:
    item: T
extend[T] Box[T]:
    function unpack(self: Self) -> T:
        return self.item
extend Box[Int]:
    function doubled(self: Self) -> Int:
        return self.item * 2
"""
    typo(box + "assert Box(1).unapck() == 1\n", "unapck", "unpack")
    typo(box + "assert Box(1).dubled() == 2\n", "dubled", "doubled")
    assert "Did you mean" not in check(box + 'ignore Box("x").dubled()\n')
    assert "Did you mean" not in check(box.replace("unpack(self", "unpack(take self") +
                                       "ignore Box(1).unapck()\n")
    for names in (("court", "count"), ("count", "court")):
        methods = "".join(f"    function {n}(self: Self) -> Int:\n        return 1\n" for n in names)
        assert "Did you mean" not in check("extend Text:\n" + methods + 'ignore "a".coult()\n')

    # Editing the imported module must change the candidates. An extension
    # of Text belongs only to its own module, even when other symbols are imported.
    module = src.parent / "model.lsyn"
    model = """module model
public struct Meter:
    value: Int
extend Meter:
    function count(self: Self) -> Int:
        return self.value
extend Text:
    function label(self: Self) -> Text:
        return self
"""
    module.write_text(model)
    imported = "from model import Meter\n"
    use = imported + "assert Meter(2).coult() == 2\n"
    typo(use, "coult", "count")
    assert "Did you mean" not in check(imported + 'ignore "a".lable()\n')
    typo(imported + 'extend Text:\n    function label(self: Self) -> Text:\n        return self\n'
         'assert "a".lable() == "a"\n', "lable", "label")
    module.write_text(model.replace("extend Text:", """    function court(self: Self) -> Int:
        return 42
extend Text:"""))
    assert "Did you mean" not in check(use)
    module.write_text(model.replace("count", "court"))
    typo(use, "coult", "court")

    # An ambiguous method added in a later cell invalidates the first hint.
    session = """extend Text:
    function count(self: Self) -> Int:
        return 42

"x".coult()
"x".count()
extend Text:
    function court(self: Self) -> Int:
        return 17

"x".coult()
"x".court()
:quit
"""
    for mode in ([], ["--jit"]):
        p = subprocess.run([cli, "repl", *mode], cwd=src.parent, input=session,
                           capture_output=True, text=True, timeout=20)
        errors = [line for line in p.stderr.splitlines() if line.startswith("error[")]
        assert p.returncode == 1 and p.stdout == "42\n17\n", p
        assert len(errors) == 2 and all("E_NAME" in line for line in errors), p
        assert errors[0].endswith("Did you mean 'count'?") and "Did you mean" not in errors[1], p
