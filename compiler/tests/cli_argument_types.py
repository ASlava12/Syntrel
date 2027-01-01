"""Argument errors follow parameter names and the source of each inferred type."""
from itertools import product
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "main.lsyn"
    (src.parent / "values.lsyn").write_text("""module values
public function outer[T](x: T, n: Int) -> T:
    return x
""")
    definitions = """import values as v
struct Pair[T]:
    first: T
    second: T = first
struct Point:
    x: Int
extend Point:
    function attach[T](self: Self, lhs: T, rhs: T) -> T:
        return lhs
function same[T](a: T, b: T) -> T:
    return a
function fields[T](x: record(a: T, z: T)) -> Int:
    return 0
function nested[T](x: ((T, T), Bool)) -> Int:
    return 0
function plain(count: Int) -> Int:
    return count
function pair[T, U](key: T, value: (T, U)) -> Int:
    return 0
"""

    def check(expr, message, bad, origin=None, prefix="const X = "):
        line = prefix + expr
        src.write_text(definitions + line + "\n")
        p = subprocess.run([cli, "check", src], text=True, capture_output=True, timeout=10)
        msg = p.stderr
        assert p.returncode == 1 and not p.stdout and "error[E_TYPE]" in msg, p
        assert message in msg and "$" not in msg and "generic parameter" not in msg, msg
        row = definitions.count("\n") + line.count("\n") + 1
        line = line.splitlines()[-1]
        def column(token):
            return len(line[:line.index(token)].encode("utf-8")) + 1

        assert f"main.lsyn:{row}:{column(bad)}\n" in msg.split("inferred")[0], msg
        if origin is None:
            assert "inferred '" not in msg, msg
        else:
            assert "inferred 'T' from this argument" in msg, msg
            assert f"main.lsyn:{row}:{column(origin)}\n" in msg.split("inferred")[-1], msg

    check('v.outer("text", "0")', "argument 'n' expected Int, found Text", '"0"')
    check('v.outer(n = "0", x = true)', "argument 'n' expected Int, found Text", '"0"')
    check('Pair("готово", true)', "argument 'second' expected Text, found Bool", "true", '"готово"')
    check('plain("x")', "argument 'count' expected Int, found Text", '"x"')
    check('same("x", true)', "argument 'b' expected Text, found Bool", "true", '"x"')
    check('same(b = true, a = "x")', "argument 'a' expected Bool, found Text", '"x"', "true")
    check('same(42, "x")', "argument 'a' expected Text, found Int", "42", '"x"')
    check('same::[Int]("x", 1)', "argument 'a' expected Int, found Text", '"x"')
    check('same("x", 1)', "argument 'a' expected Int, found Text", '"x"', prefix="const X: Int = ")
    check('pair(true, "x")', "expected (Bool, U), found Text", '"x"')
    check('nested((("x", true), false))', "expected ((T, T), Bool)", "true", '"x"')
    check('fields(record(z = "x", a = true))', "expected record(a: T, z: T)", '"x"', "true")
    check('Point(0).attach(rhs = true, lhs = "x")', "argument 'lhs' expected Bool, found Text", '"x"', "true")
    check('f("x")', "argument 1 expected Int, found Text", '"x"',
          prefix="function run(f: (Int) -> Int effects []) -> Int:\n    return ")

    # The first member binds Item. Failure at the next member must still
    # describe the original equation with its known prefix and named hole.
    conflict = """interface Reader[K, V]:
    function first(self: Self) -> V
    function second(self: Self, key: K) -> V
struct Box:
    n: Int
extend Box:
    function first(self: Self) -> Int:
        return self.n
    function second(self: Self, key: Text) -> Bool:
        return true
function pick[K, S: Reader[K, Item], Item](x: S, key: K) -> Item:
    return x.second(key)
function probe():
    ignore pick::[Text](Box(7), "test")
"""
    src.write_text(conflict)
    result = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
    assert result.returncode == 1 and "error[E_INTERFACE]" in result.stderr, result.stderr
    assert "method 'second' of Box conflicts with inferred interface Reader[Text, Item]" in result.stderr
    assert "main.lsyn:14:12" in result.stderr
    fixed = conflict.replace("-> Bool:\n        return true", "-> Int:\n        return self.n")
    src.write_text(fixed.replace("ignore pick", "assert pick").rstrip() + " == 7\nprobe()\n")
    subprocess.run([cli, "start", src], check=True, timeout=30)

    # Concrete parts of an outer callable can specialize a named
    # callback without importing its caller's unresolved type variables.
    callbacks = """from std import iter, list

function identity[T](x: T) -> T:
    return x
function first[A, B](pair: (A, B)) -> A:
    val (a, b) = pair
    ignore b
    return a
function partial[Marker, T](x: T) -> T:
    return x
function apply[X, Y](f: (X) -> Y effects [], arg: X) -> Y:
    return f(arg)
function next_pair[T](pair: (T, Bool)) -> T:
    val (a, b) = pair
    ignore b
    return a
function nested[B, C](f: ((Int, B)) -> C effects []) -> C:
    return f((1, true))
function probe() -> Int:
    val a = apply(identity, "abc")
    val b = list.collect(iter.map([1, 2, 3], partial::[Text]))
    val c = list.collect(iter.map([(1, true), (2, false)], first))
    assert a == "abc"
    assert b == [1, 2, 3]
    assert c == [1, 2]
    return nested(next_pair)
assert probe() == 1
struct Box[T]:
    value: T
interface Read[T]:
    function read(self: Self) -> T
extend[T] Box[T]:
    function read(self: Self) -> T:
        return self.value
function pull[X: Read[T], T](x: X) -> T:
    return x.read()
function checked[T](x: T) -> Result[T]:
    if false:
        return Err("unused")
    return Ok(x)
assert list.collect(iter.map([Box("a"), Box("b")], pull)) == ["a", "b"]
match apply(checked, 42):
    case Ok(value):
        assert value == 42
    case Err(_):
        assert false
const ALIAS_RESULT = do:
    val id = identity
    assert id(true)
    id(42)
assert ALIAS_RESULT == 42
function aliases():
    val f = identity
    val identity = 3
    val g = f
    val h = partial::[Text]
    val i: (Int) -> Int effects [] = f
    assert i(4) == 4
    assert f(42) == 42
    assert g("hi") == "hi"
    assert h(true)
    assert h::[Int](7) == 7
    assert identity == 3
    assert list.collect(iter.map(["ok"], f)) == ["ok"]
    assert list.collect(iter.map([1, 2], (x) => f(x + 1))) == [2, 3]
    if true:
        val f = 2
        assert f == 2
    assert f(true)
    val r = range
    assert list.collect(r(3)) == [0,1,2]
aliases()
function nested_aliases(n: Int):
    val f = identity
    val values = list.map([1, 2], x => list.map([3], y => f(x + y + n)))
    assert values == [[5], [6]]
    assert list.map([1,2], f => f+1) == [2,3]
    assert f(x = "ok") == "ok"
nested_aliases(1)
val collect = list.collect
val m = list.map
assert collect(range(2)) == [0,1]
assert m([true],identity) == [true]
val read_value = pull
assert list.collect(iter.map([Box(7)], read_value)) == [7]
val choose = first
assert list.collect(iter.map([("ok", true)], choose)) == ["ok"]
val safe = checked
match apply(safe, 42):
    case Ok(value):
        assert value == 42
    case Err(_):
        assert false
function nested_key[A, B](item: record(data: (A, B), live: Bool)) -> A:
    return first(item.data)
function contextual_products():
    val key = first::[UInt[8]]
    assert key((255, true)) == 255
    assert key((7, identity("tea"))) == 7
    val from_record = nested_key::[UInt[8]]
    assert from_record(record(live = true, data = (3, "ok"))) == 3
    val plain: UInt[8] = first((8, false))
    assert plain == 8
    val empty = first::[List[Int]]
    assert empty(([], "a")).is_empty()
    val decimal = first::[Float[32]]
    assert decimal((1.5, 0)) == 1.5
contextual_products()
function compare_pair[A, B](pair: (A, B), other: A) -> Bool:
    ignore pair
    ignore other
    return true
val n: UInt[8] = 4
assert compare_pair((4, true), n)
assert compare_pair(other = n, pair = (4, true))
function compare_record[A, B](item: record(data: (A, B), live: Bool), anchor: A) -> Bool:
    ignore item
    ignore anchor
    return true
assert compare_record(record(live = true, data = (3, "ok")), n)
assert compare_record(anchor = n, item = record(data = (3, "ok"), live = false))
function head[T](items: (T, T)) -> T:
    val (a, b) = items
    ignore b
    return a
function by_name[T](items: record(a: T, z: T)) -> T:
    return items.z
function mark(inout n: UInt[8]) -> UInt[8]:
    n += 1
    return n
function run_pairs():
    var n: UInt[8] = 4
    assert head((4,n)) == 4
    assert head((n,4)) == 4
    assert by_name(record(z = n, a = 1)) == 4
    assert by_name(record(z = 2, a = n)) == 2
    assert head((5, mark(inout n))) == 5
    assert n == 5
    val f: Float[32] = 1.5
    assert head((1.5, f)) == f
run_pairs()
function mixed_values[A, B](other: A, pair: (A, B)) -> Bool:
    ignore pair
    ignore other
    return true
assert mixed_values(4, (n, 1))
function list_key[A, B](rows: List[(A, B)]) -> A:
    val (key, value) = rows[0]
    ignore value
    return key
val byte_list = list_key::[UInt[8]]
assert byte_list([(1, "tea"), (2, "coffee")]) == 1
function array_key[A, B](rows: Array[(A, B), 2]) -> A:
    val (key, value) = rows[0]
    ignore value
    return key
val byte_array = array_key::[UInt[8]]
assert byte_array(Array((1, "tea"), (2, "coffee"))) == 1
function take_key[A, B](rows: List[Array[(A, B), 2]]) -> A:
    val (key, value) = rows[0][0]
    ignore value
    return key
function data[A, B](rows: List[record(key: A, item: B)]) -> A:
    return rows[0].key
val nested_byte = take_key::[UInt[8]]
assert nested_byte([Array((1, true), (2, false)), Array((3, false), (4, true))]) == 1
val data_byte = data::[UInt[8]]
assert data_byte([record(item = "a", key = 2), record(key = 3, item = "b")]) == 2
"""
    src.write_text(callbacks)
    for command in ("start", "start-jit"):
        subprocess.run([cli, command, src], check=True, timeout=30)
    app = src.parent / "callbacks"
    subprocess.run([cli, "build", src, app], check=True, timeout=30)
    subprocess.run([app], check=True, timeout=10)

    def rejected(source, code, message, location=None):
        src.write_text(source)
        result = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=20)
        assert result.returncode == 1 and f"error[{code}]" in result.stderr, result.stderr
        assert message in result.stderr, result.stderr
        if location:
            assert f"main.lsyn:{location}" in result.stderr, result.stderr
            assert "$" not in result.stderr and "<pending-error>" not in result.stderr, result.stderr
        return result.stderr

    # Keep data types and effects identical in all 25 mode combinations.
    access = {"": "passing by value", "borrow ": "read-only access ('borrow')",
              "inout ": "exclusive mutable access ('inout')", "take ": "ownership transfer ('take')",
              "share ": "shared access ('share')"}
    for want, have in product(access, repeat=2):
        sample = f"""function test(id: Int, {have}n: Shared[Int]) -> Int:
    effects [mutate, identity]
    return id
val callback: (Int, {want}Shared[Int]) -> Int effects [mutate, identity] = test
"""
        if want == have:
            src.write_text(sample)
            subprocess.run([cli, "check", src], capture_output=True, check=True, timeout=10)
        else:
            rejected(sample, "E_TYPE", f"Callback parameter 2 expects {access[want]}, found {access[have]}")

    transferred = Path(__file__).with_name("fixtures") / "callback_ownership.lsyn"
    for mode in ("start", "start-jit"):
        subprocess.run([cli, mode, transferred], check=True, timeout=30)
    subprocess.run([cli, "build", "-O2", transferred, app], check=True, timeout=30)
    subprocess.run([app], check=True, timeout=10)
    calls = transferred.read_text()
    for name in ("read", "inspect"):
        rejected(calls.replace("second, label", f"second, {name}"), "E_TYPE",
                 "Callback parameter 2 expects ownership transfer ('take'), found read-only access ('borrow')",
                 "27:37")
    rejected(calls.replace("[] = read", "[] = label"), "E_TYPE",
             "Callback parameter 2 expects read-only access ('borrow'), found ownership transfer ('take')")
    multiple = rejected(calls.replace("(Int, borrow Key)", "(borrow Int, take Key)"), "E_TYPE",
                        "Callback parameter 1 expects read-only access ('borrow'), found passing by value")
    assert "Callback parameter 2" not in multiple, multiple
    # A different parameter type should still report the type problem first.
    wrong = rejected(calls.replace("borrow Key) -> Text", "take Int) -> Text"), "E_TYPE", "Key")
    assert "Callback parameter" not in wrong, wrong

    # Report the required ownership mode even when the callable has no parameter names.
    modes = """function change(inout n: Int):
    n += 1
function keep(share n: Shared[Int]) -> Int:
    return n.get()
function eat(take n: Int) -> Int:
    return n
val f: (inout Int) -> Unit effects [mutate] = change
val g: (share Shared[Int]) -> Int effects [] = keep
val h: (take Int) -> Int effects [] = eat
var x = 1
val frozen = 2
val token = Shared(3)
"""
    for call, edit, marker in (
            ("change(n = x)", "inout x", "mutating argument 'n'"),
            ("change(borrow x)", "inout x", "requires explicit inout"),
            ("f(x)", "inout x", "argument 1 of the function value"),
            ("ignore eat(frozen)", "take frozen", "transfer ownership"),
            ("ignore h(frozen)", "take frozen", "argument 1 of the function value"),
            ("ignore keep(token)", "share token", "shared argument 'n'"),
            ("ignore g(token)", "share token", "argument 1 of the function value")):
        error = rejected(modes + call + "\n", "E_ACCESS", marker)
        assert f"Use '{edit}'" in error, error
        name = edit.split()[1]
        corrected = call.replace("borrow ", "").replace(name + ")", edit + ")")
        src.write_text(modes + corrected + "\n")
        subprocess.run([cli, "check", src], capture_output=True, check=True, timeout=10)
    immutable = rejected(modes + "f(frozen)\n", "E_ACCESS", "'frozen' is immutable")
    assert "immutable binding declared here" in immutable and "Use 'inout frozen'" not in immutable
    temporary = rejected(modes + "change(1)\n", "E_ACCESS", "Pass a mutable variable")
    assert "Use 'inout 1'" not in temporary
    places = modes + """struct Counter:
    var count: Int
    fixed: Int
var c = Counter(0, 0)
var values = [1, 2]
function step(inout n: Int) -> Int:
    n += 1
    return n
function add(delta: Int, inout target: Int):
    target += delta
"""
    for call, old, edit in (
            ("x |> change", "|> change", "|> inout change"),
            ("x |> add((c.count |> step), inout it)", "|> step", "|> inout step"),
            ("x |> change(it)", "it", "inout it"),
            ("x |> change(n = it)", "it", "inout it"),
            ("x |> add(3, it)", "it", "inout it"),
            ("values[0] |> f", "|> f", "|> inout f"),
            ("c.count |> f(it)", "it", "inout it"),
            ("ignore frozen |> eat", "|> eat", "|> take eat"),
            ("ignore x |> h(it)", "it", "take it"),
            ("ignore token |> g", "|> g", "|> share g"),
            ("ignore token |> keep(it)", "it", "share it"),
            ("x |> borrow change", "borrow", "inout"),
            ("x |> f(borrow it)", "borrow", "inout")):
        hint = f"Replace '{old}' with '{edit}'" if old == "borrow" else f"Use '{edit}'"
        pipeline = rejected(places + call + "\n", "E_ACCESS", hint)
        assert "<pipe:" not in pipeline, pipeline
        src.write_text(places + call.replace(old, edit) + "\n")
        subprocess.run([cli, "check", src], capture_output=True, check=True, timeout=10)
    for call, reason in (
            ("frozen |> change", "'frozen' is immutable"),
            ("c.fixed |> change", "immutable field"),
            ("ignore c.count |> eat", "whole binding"),
            ("(x + 1) |> change", "mutable variable"),
            ("x |> eat(take it) |> change", "mutable variable")):
        pipeline = rejected(places + call + "\n", "E_ACCESS", reason)
        assert "Use '" not in pipeline and "<pipe:" not in pipeline, pipeline
    mismatch = rejected(modes + 'var text = "abc"\nf(text)\n', "E_ACCESS", "requires explicit inout")
    assert "Use 'inout text'" not in mismatch
    loan = rejected("""function eat(take n: Int) -> Int:
    return n
function relay(borrow n: Int) -> Int:
    return eat(n)
""", "E_ACCESS", "Pass an owned value")
    assert "Use 'take n'" not in loan
    rejected(modes + "change(inout frozen)\n", "E_MUTABILITY", "requires a mutable binding")

    # Point at the keyword, including when a pipeline rewrites its input.
    passing = """function plain(n: Int) -> Int:
    return n
function peek(borrow n: Int) -> Int:
    return n
val p: (Int) -> Int effects [] = plain
val b: (borrow Int) -> Int effects [] = peek
var x = 1
"""
    for expression, keyword, subject in (
            ("plain(n = inout x)", "inout", "parameter 'n' takes its argument by value"),
            ("peek(take x)", "take", "parameter 'n' borrows its argument"),
            ("p(borrow x)", "borrow", "parameter 1 of the function value"),
            ("b(share x)", "share", "parameter 1 of the function value"),
            ("x |> inout plain", "inout", "parameter 'n'"),
            ("x |> plain(take it)", "take", "parameter 'n'"),
            ("1 |> borrow plain", "borrow", "parameter 'n'"),
            ("x |> share p", "share", "parameter 1 of the function value"),
            ("plain(\n    n = borrow   x\n)", "borrow", "parameter 'n'")):
        source = passing + "ignore " + expression + "\n"
        prefix = source[:source.rindex(keyword)]
        line = prefix.count("\n") + 1
        column = len(prefix.rsplit("\n", 1)[-1]) + 1
        error = rejected(source, "E_ACCESS", subject, f"{line}:{column}")
        assert f"Remove '{keyword}'" in error and "<pipe:" not in error, error
        assert error.splitlines()[-1].strip().endswith("|" + " " * column + "^" * len(keyword)), error
        src.write_text(passing + "ignore " + expression.replace(keyword + " ", "") + "\n")
        subprocess.run([cli, "check", src], capture_output=True, check=True, timeout=10)
    rejected(modes + "change(borrow x)\n", "E_ACCESS", "Use 'inout x'", "13:8")

    # The source of a contextual type can follow the failing value.
    # Check the two locations independently of the order of evaluation.
    origin_note = "expected type inferred from this value"

    def two_sites(source, bad, origin, message, code="E_TYPE"):
        def site(token):
            before = source[:source.rindex(token)]
            return f"{before.count(chr(10)) + 1}:{len(before.rsplit(chr(10), 1)[-1]) + 1}"

        error = rejected(source, code, message, site(bad))
        assert error.count(origin_note) == 1, error
        note = error.split(origin_note)[1].splitlines()[0]
        assert note.endswith("main.lsyn:" + site(origin)), error

    for expression in ("iter.contains([256], byte)", "iter.index_of(Array(1, 256), byte)",
                       "iter.contains(target = byte, source = [256])"):
        two_sites(f"from std import iter\nval byte: UInt[8] = 2\nignore {expression}\n",
                  "256", "byte", "outside the representable range of UInt[8]", "E_LITERAL")
    rejected("from std import iter\nval byte: UInt[8] = 2\nval fixed = [1, 2]\nignore iter.contains(fixed, byte)\n",
             "E_TYPE", "expected Int, found UInt[8]")
    rejected("from std import iter\nignore iter.contains([], None)\n", "E_INFER", "empty List requires")
    pairs = """\
function second[S: Iterable[C], C: Iterator[(A,B)], A, B](xs: S, key: A) -> Option[B]:
    return None
val byte: UInt[8] = 2
"""
    for rows in ('[(256, "X")]', 'Array((1, "X"), (256, "Y"))'):
        two_sites(pairs + f"ignore second({rows}, byte)\n", "256", "byte",
                  "outside the representable range of UInt[8]", "E_LITERAL")
    two_sites(pairs + 'ignore second([(1, "X"), (2, true)], byte)\n', "true", '"X"',
              "expected Text, found Bool")
    rejected(pairs + "ignore second([], byte)\n", "E_INFER", "empty List requires")
    for expression in ("level + 256", "256 + level", "level == 256", "256 < level",
                       "level + 1 + 256", "1 + level + 256", "1 + 256 + level",
                       "1 + 2 + 256 + level", "1 + 2 + level + 256", "-1 + 2 + level",
                       "level + (256 // 2)", "(256 // 2) * level", "1 + 2 * 256 + level",
                       "(1 + 2 + 256) == level", "[256 * 2, level]", "[level, 2 * 256]",
                       "level & ~256", "(256 >> 1) | level", "level + (256 ** 0)",
                       "[1 + (256 >> 1), level]", "level & ~(256 << 1 >> 2)"):
        two_sites(f"val level: UInt[8] = 4\nignore {expression}\n",
                  "-1" if "-1" in expression else "256", "level",
                  "outside the representable range of UInt[8]", "E_LITERAL")
    assert origin_note not in rejected("val x: UInt[8] = 1 + 2 + 256\nignore x\n",
                                       "E_LITERAL", "outside the representable range")
    rejected("val n = 1\nval level: UInt[8] = 4\nignore n + 2 + level\n",
             "E_TYPE", "expected Int, found UInt[8]")
    for mixed in ("n * 3", "identity(2) + 1", "n << 2", "1 + n ** 3",
                  "~n", "identity(1) << 2"):
        rejected("function identity[T](x: T) -> T:\n    return x\n"
                 f"val n = 2\nval level: UInt[8] = 4\nignore level + ({mixed})\n",
                 "E_TYPE", "expected UInt[8], found Int")
    for op in ("<<", ">>", "**"):
        two_sites("val flags: UInt[8] = 15\nval bit: UInt[16] = 2\n"
                  f"ignore flags & ~(1 {op} (bit + 65536))\n", "65536", "bit",
                  "outside the representable range of UInt[16]", "E_LITERAL")
    for invalid, message in (("1 << true", "shift requires integer operands"),
                             ("2 ** 2.5", "a Float exponent requires a Float base")):
        rejected(f"val level: UInt[8] = 4\nignore level + ({invalid})\n", "E_TYPE", message)
    two_sites("ignore [1, true]\n", "1", "true", "expected Bool, found Int")
    two_sites("ignore Array(1, 2.5)\n", "2.5", "1", "expected Int, found Float")
    two_sites('ignore [Some(1), None, Some("x")]\n', "1", '"x"', "expected Text, found Int")
    two_sites('ignore [record(a = [true], b = 1), record(b = 2, a = ["x"])]\n',
              '"x"', "true", "expected Bool, found Text")
    two_sites('val xs = [true]\nignore [xs, ["x"]]\n', '"x"', "xs", "expected Bool, found Text")
    two_sites("val n: UInt[8] = 4\nignore [256, n]\n",
              "256", "n", "outside the representable range", "E_LITERAL")
    two_sites('val item = if true:\n    "yes"\nelse:\n    false\nignore item\n',
              "false", '"yes"', "expected Text, found Bool")
    two_sites("""val item = if true:
    ([], [false])
else:
    match 1:
        case 0:
            ([1], [])
        case _:
            ([], ["oops"])
ignore item
""", '"oops"', "false", "expected Bool, found Text")
    two_sites('ignore [true, Array(1, "x")]\n', "1", '"x"', "expected Text, found Int")
    for source in ('val xs: List[Bool] = [true, "x"]\n',
                   'function test(x: Int) -> Bool:\n    return true\nignore [false, test("bad")]\n'):
        assert origin_note not in rejected(source, "E_TYPE", "found Text")
    for mode in ([], ["--jit"]):
        result = subprocess.run([cli, "repl", *mode], input=":type [1, true]\n:type [1, 2]\n:quit\n",
                                capture_output=True, text=True, timeout=20)
        assert result.returncode == 1 and result.stdout.strip() == "List[Int]", result
        assert result.stderr.count(origin_note) == 1 and "<repl:1>:1:2" in result.stderr, result
        assert origin_note + ": <repl:1>:1:5" in result.stderr, result

    rejected("""from std import iter
function missing[T, U](x: T) -> T:
    return x
function probe():
    ignore iter.map(range(4), missing)
""", "E_INFER", "generic parameter 'U' of function reference 'missing'")
    rejected("""from std import iter
function pair[T](x: (T, T)) -> T:
    val (a, b) = x
    ignore b
    return a
ignore iter.map([(1, true)], pair)
""", "E_TYPE",
             "function 'pair' needs one type for 'T', but tuple item 1 of parameter 'x' requires Int and tuple item 2 of parameter 'x' requires Bool", "6:30")
    rejected("""function identity[T](x: T) -> T:
    return x
val f: (Int) -> Bool effects [] = identity
""", "E_TYPE",
             "parameter 'x' requires Int and result requires Bool", "3:35")
    rejected("""function keep[T, U](x: T, y: U) -> T:
    ignore y
    return x
val f: (Int, Bool) -> Int effects [] = keep::[Text]
""", "E_TYPE",
             "the explicit type argument requires Text and parameter 'x' requires Int", "4:40")
    rejected("""function same[T](a: T, b: T) -> T:
    ignore b
    return a
val f: (Int, Text) -> Int effects [] = same
""", "E_TYPE",
             "parameter 'a' requires Int and parameter 'b' requires Text", "4:40")
    rejected("""function same[T](a: Option[T], b: T) -> T:
    ignore a
    return b
val f: (Option[Int], Text) -> Int effects [] = same
""", "E_TYPE",
             "type argument 1 of parameter 'a' requires Int and parameter 'b' requires Text", "4:48")
    rejected("""function identity[T](x: T) -> T:
    return x
val f: (Int, Text) -> Bool effects [] = identity
""", "E_TYPE",
             "function 'identity' has 1 parameter, expected 2", "3:41")
    rejected("""from std import iter
function convert[T](x: List[T]) -> T:
    return x[0]
ignore iter.map(range(4), convert)
""", "E_TYPE",
             "parameter 'x', expected Int, found List[T]", "4:27")
    rejected("""function same[T](pair: record(a: T, b: T)) -> T:
    return pair.a
val f: (record(a: Text, b: Int)) -> Text effects [] = same
""", "E_TYPE",
             "field 'a' of parameter 'pair' requires Text and field 'b' of parameter 'pair' requires Int", "3:55")
    rejected("""function checked[T](x: T) -> Result[T]:
    if false:
        return Err("unused")
    return Ok(x)
val f: (Int) -> Result[Bool, Text] effects [] = checked
""", "E_TYPE", "parameter 'x' requires Int and type argument 1 of result requires Bool", "5:49")
    rejected("""from std import iter
function noisy[T](x: T) -> T:
    effects [io]
    return x
ignore iter.map(range(4), noisy)
""", "E_EFFECT", "publishes effects [io], outside expected callable bound []", "5:27")
    inferred = rejected("""from std import iter
function noisy[T](x: T) -> T:
    ignore stdout.write_line("seen")
    return x
ignore iter.map(range(4), noisy)
""", "E_EFFECT", "may have 'io'", "5:27")
    assert "I/O performed here" in inferred and "main.lsyn:3:12" in inferred, inferred
    for operator in ("%", "//", "&", "|", "^"):
        rejected(f'function wrong(s: Text):\n    ignore s {operator} 2\n', "E_TYPE",
                 f"operator '{operator}' requires integer operands, found Text and Int")

    alias = """function identity[T](x: T) -> T:
    return x
function probe():
    val f = identity
    """
    rejected(alias + "f = identity\n", "E_MUTABILITY", "cannot assign to immutable binding 'f'")
    rejected(alias + "val f = 5\n", "E_NAME", "duplicate binding 'f'")
    rejected(alias + "ignore f\n", "E_INFER", "generic function bound here")
    rejected(alias + 'ignore f::[Int]("oops")\n', "E_TYPE", "argument 'x' expected Int, found Text")
    rejected(alias + "val bad: (Int) -> Bool effects [] = f\n", "E_TYPE",
             "parameter 'x' requires Int and result requires Bool")
    rejected(alias + "val fixed: (Int) -> Int effects [] = f\n    ignore fixed(true)\n",
             "E_TYPE", "expected Int")
    rejected("""from std import iter
function noisy[T](x: T) -> T:
    ignore stdout.write_line("seen")
    return x
val f = noisy
ignore iter.map(range(4), f)
""", "E_EFFECT", "may have 'io'", "6:27")

    choose = """function choose[A, B](x: A, y: B) -> A:
    ignore y
    return x
val pick = choose::[Text]
"""
    for call, message, location in [
        ("ignore pick(3, true)", "argument 'x' expected Text, found Int", "5:13"),
        ("ignore pick(y = true, x = 3)", "argument 'x' expected Text, found Int", "5:27"),
        ('val n: Int = pick("x", 1)', "result of 'pick' expected Int, found Text", "5:14"),
    ]:
        error = rejected(choose + call + "\n", "E_TYPE", message, location)
        assert "binding 'pick' fixes 'A' to Text:" in error and "main.lsyn:4:5" in error, error
    other = rejected(choose + 'ignore pick::[Bool]("ok", 42)\n', "E_TYPE", "argument 'y' expected Bool, found Int")
    assert "fixes" not in other, other
    success = rejected("""function safe[A, B](x: A, y: B) -> Result[A]:
    ignore y
    if false:
        return Err("unused")
    return Ok(x)
val test = safe::[Text]
val r: Result[Int, Text] = test("ok", 1)
""", "E_TYPE", "success type of 'test' expected Int, found Text", "7:28")
    assert "binding 'test' fixes 'A' to Text:" in success and "main.lsyn:6:5" in success, success
    repeated = """function req[A, B](pair: (A, B), same: B) -> Bool:
    ignore pair
    ignore same
    return true
val check = req::[Text]
"""
    other = rejected(repeated + 'ignore check(("x", 1), true)\n', "E_TYPE", "inferred 'B' from this argument")
    assert "fixes" not in other, other
    shape = rejected(repeated + "ignore check(3, true)\n", "E_TYPE", "argument 'pair' expected (Text, Bool), found Int")
    assert "fixes" not in shape, shape
    numeric = """function first[A, B](item: (A, B)) -> A:
    val (a, b) = item
    ignore b
    return a
val key = first::[UInt[8]]
"""
    rejected(numeric + "ignore key((256, true))\n", "E_LITERAL", "representable range of UInt[8]", "6:13")
    typed = rejected(numeric + "val n: Int = 1\nignore key((n, true))\n", "E_TYPE",
                     "expected (UInt[8], B), found (Int, Bool)", "7:13")
    assert "binding 'key' fixes 'A' to UInt[8]" in typed, typed

    # A typed sibling can occur after the literal. It supplies the width
    # without weakening checks for an overflowing or nonliteral operand.
    siblings = """function both[T](p: (T, T)) -> Bool:
    ignore p
    return true
val n: UInt[8] = 1
"""
    rejected(siblings + "ignore both((256, n))\n", "E_LITERAL", "representable range of UInt[8]", "5:14")
    different = rejected(siblings + "val a: Int = 1\nignore both((n, a))\n", "E_TYPE",
                         "inferred 'T' from this argument", "6:17")
    assert "main.lsyn:6:14" in different, different

    # Place the typed anchor at every subset of five positions, including
    # no anchor (ordinary defaults), with two source orders per combination.
    code = '''function all_equal[T](p: (T, T), r: record(a: T, z: T), other: T) -> Bool:
    val (a, b) = p
    return a == b and a == r.a and a == r.z and a == other
'''
    for i, (kind, lit) in enumerate([('UInt[8]', '7'), ('Int[16]', '-7'), ('Float[32]', '1.25')]):
        code += f'val n{i}: {kind} = {lit}\n'
        for seq in product((lit, f'n{i}'), repeat=5):
            x, y, a, z, v = seq
            code += f'assert all_equal(({x},{y}), record(z = {z}, a = {a}), {v})\n'
            code += f'assert all_equal(other = {v}, r = record(a = {a}, z = {z}), p = ({x}, {y}))\n'
    # A repeated slot may get its type from either position of either
    # product. Keep typed siblings visible before defaulting literals.
    code += """function same_pair[T](a: (T, T), b: (T, T)) -> T:
    val (first, _) = a
    return first
function same_fields[T](a: record(x: T, y: T), b: record(x: T, y: T)) -> T:
    return a.x
"""
    for i, lit in enumerate(("7", "-7", "1.25")):
        for a, b, c, d in product((lit, f"n{i}"), repeat=4):
            code += f"assert same_pair(({a}, {b}), ({c}, {d})) == {lit}\n"
            code += (f"assert same_fields(record(x = {a}, y = {b}), "
                     f"record(y = {d}, x = {c})) == {lit}\n")
    src.write_text(code)
    subprocess.run([cli, "start", src], check=True, timeout=30)

    rows = """function keys[A, B](rows: List[(A, B)]) -> A:
    val (key, value) = rows[0]
    ignore value
    return key
val get = keys::[UInt[8]]
"""
    rejected(rows + 'ignore get([(256, "tea")])\n', "E_LITERAL", "representable range of UInt[8]", "6:14")
    rejected(rows + 'ignore get([(1, "tea"), (256, "coffee")])\n', "E_LITERAL",
             "representable range of UInt[8]", "6:26")
    rejected(rows + 'ignore get([(1, "tea"), (2, true)])\n', "E_TYPE",
             "expected Text, found Bool", "6:29")
    rejected(rows + 'ignore get([])\n', "E_INFER", "empty List requires", "6:12")

    # Complementary rows supply one another's missing types. Reordered
    # fields and inout calls keep their original evaluation order.
    grouped = """function step(inout n: Int, x: Int) -> Int:
    n = n * 10 + x
    return x
function keys[A, B](rows: List[(A, B)]) -> A:
    val (key, value) = rows[0]
    ignore value
    return key
function run():
    var n = 0
    val pairs = [([step(inout n, 1)], [], [step(inout n, 2)]), ([], [step(inout n, 3)], [step(inout n, 4)])]
    assert n == 1234
    assert pairs[1] == ([], [3], [4])
    val records = [record(a = [], b = [step(inout n, 5)]), record(b = [], a = [step(inout n, 6)])]
    assert n == 123456
    assert records[0].a.is_empty()
    assert records[1].a == [6]
    val get = keys::[UInt[8]]
    assert get([(1, []), (2, [3])]) == 1
    val nested = [Array(([], [1]), ([], [2])), Array(([true], []), ([false], []))]
    assert nested[1][0] == ([true], [])
    val values = [None, Some(4)]
    assert values[1] == Some(4)
run()
const ITEMS = [([], [1]), ([true], [])]
assert ITEMS[0] == ([], [1])
val items = [[], [3], []]
assert items[0].is_empty()
val arrays = Array([], [1, 2])
assert arrays[1] == [1, 2]
val multi = [[[], []], [[1], []]]
assert multi[1][0] == [1]
val known: List[Text] = ["known"]
val mixed = [[], known]
assert mixed[1] == known
val options = [None, Some("ok")]
assert options[1] == Some("ok")
"""
    src.write_text(grouped)
    for command in ("start", "start-jit"):
        subprocess.run([cli, command, src], check=True, timeout=30)
    app = src.parent / "grouped"
    subprocess.run([cli, "build", src, app], check=True, timeout=30)
    subprocess.run([app], check=True, timeout=10)
    rejected("ignore [([], []), ([1], [])]\n", "E_INFER", "empty List requires", "1:14")
    rejected("ignore Array([], [])\n", "E_INFER", "empty List requires", "1:14")
    rejected("ignore [([], true), ([1], 3)]\n", "E_TYPE", "expected Bool, found Int", "1:27")
    rejected("ignore [None, None]\n", "E_INFER", "cannot infer generic parameter")
    rejected("ignore [Array(), Array(1)]\n", "E_ARGUMENT", "element count differs")
    rejected("ignore [[1], [], [missing]]\n", "E_NAME", "missing")
    # Retrying entire rows here would double the work at each level.
    nested = "[]"
    for depth in range(1, 65):
        nested = f"[(identity({nested}), []), ([], [])]"
        # Exercise compiler stack retries with different frame sizes under ASan.
        if depth in (16, 24, 32, 48, 64):
            rejected("function identity[T](x: T) -> T:\n    return x\nignore " + nested + "\n",
                     "E_INFER", "empty List requires")

    # Repeated parameters share only their own positions. Source order
    # also applies to side effects when arguments are passed by name.
    joint = """function choose[T](a: T, b: T) -> T:
    return a
function rows[T](x: List[T], y: List[T]) -> List[T]:
    return x
function pair[A, B](x: (A, B), y: (A, B)) -> (A, B):
    return y
function step(inout n: Int, x: Int) -> Int:
    n = n * 10 + x
    return x
const MASK: UInt[8] = ~(1 << 2)
function check_masks():
    val flags: UInt[8] = 15
    val bit: UInt[16] = 2
    assert (flags & MASK) == 11
    assert (flags & ~(1 << bit)) == 11
    assert (~~(1 << bit) | flags) == 15
    val wide: UInt[16] = 256
    assert (flags | (1 >> wide)) == flags
    assert (1 ** wide) + flags == 16
    assert (flags | (1 >> 256)) == flags
    assert (1 ** 256) + flags == 16
    assert ((1 << bit >> 1) & flags) == 2
    val shifted: UInt[8] = (1 + 1) << bit
    assert shifted == 8
    var ticks = 0
    val mask_pair = choose((1 << step(inout ticks, 1), flags), (flags, 2 ** step(inout ticks, 2)))
    assert ticks == 12 and mask_pair == (2, flags)
    val masks = [1 << step(inout ticks, 3), flags, 1 >> step(inout ticks, 4)]
    assert ticks == 1234 and masks == [8, 15, 0]
    val piped = (1 << step(inout ticks, 5)) |> choose(it, flags)
    assert ticks == 12345 and piped == 32
check_masks()
function run():
    val n: UInt[8] = 4
    val xs = choose([1], [n])
    val check: List[UInt[8]] = xs
    assert check == [1]
    val a = choose(([], [1]), ([true], []))
    assert a == ([], [1])
    val b = pair(([], [n]), ([false], [1]))
    assert b == ([false], [1])
    val c = rows([([], [1])], [([true], [])])
    assert c == [([], [1])]
    val d = choose(record(a = [], b = [n]), record(b = [1], a = [true]))
    assert d.b == [n]
    var counter = 0
    val e = choose(b = ([], [step(inout counter, 1)]), a = ([step(inout counter, 2)], []))
    assert counter == 12 and e == ([2], [])
run()
function separate[A, B](a: A, b: B, c: A, d: B) -> (A, B):
    return (a, b)
const DELTA: UInt[8] = (2 + 3) * 4
val byte: UInt[8] = 4
val sum = choose(2 * 3, byte)
assert sum == 6 and sum + byte == 10
val pieces = choose((1 + 2, byte), (byte, 2 * 3))
assert pieces == (3, 4)
val piped = (1 + 2) |> choose(it, byte)
assert piped + byte == 7
val bounds = [1 + 2, byte, 5 * 2]
assert bounds == [3, 4, 10]
val branch = if true:
    (2 + 3) * 4
else:
    byte
assert branch == DELTA
val parts = separate([1], ["x"], [byte], [])
val confirmed: (List[UInt[8]], List[Text]) = parts
assert confirmed == ([1], ["x"])
val alias = choose
assert alias([([], [1])], [([true], [])]) == [([], [1])]
struct Duo[T]:
    a: T
    b: T
val duo = Duo(([], [1]), ([false], []))
assert duo.b == ([false], [])
"""
    src.write_text(joint)
    for mode in ("start", "start-jit"):
        subprocess.run([cli, mode, src], check=True, timeout=30)
    app = src.parent / "joint"
    subprocess.run([cli, "build", src, app], check=True, timeout=30)
    subprocess.run([app], check=True, timeout=30)
    repeated_rows = """function pair[T](x: List[T], y: List[T]) -> List[T]:
    return y
val x: UInt[8] = 4
"""
    rejected(repeated_rows + "ignore pair([256], [x])\n", "E_LITERAL", "UInt[8]", "4:14")
    rejected(repeated_rows + "ignore pair([], [])\n", "E_INFER", "empty List")
    rejected(repeated_rows + "ignore pair([true], [x])\n", "E_TYPE", "expected Bool, found UInt[8]", "4:22")

    # Generic enum variants can jointly determine independent payloads.
    # Named fields are evaluated in source order. A local callable named
    # Some still shadows the constructor.
    variants = """const ITEMS = [Some(([], [1])), None, Some(([true], []))]
const ITEM = if true:
    Ok(1)
else:
    Err("failed")
assert ITEMS[2] == Some(([true], []))
assert ITEM == Ok(1)
enum Outcome[A, B]:
    Pending
    Found(value: A)
    Failed(reason: B)
    Both(value: A, reason: B)
function choose[T](a: T, b: T) -> T:
    ignore b
    return a
function step(inout n: Int, x: Int) -> Int:
    n = n * 10 + x
    return x
function example(flag: Bool):
    var n = 0
    val batch = [Pending, Both(reason = [step(inout n, 1)], value = []), Found([step(inout n, 2)]), Failed([])]
    assert n == 12
    assert batch[1] == Both([], [1])
    val item = if flag:
        Ok([step(inout n, 3)])
    else:
        Err("offline")
    match item:
        case Ok(values):
            assert flag and n == 123 and values == [3]
        case Err(reason):
            assert not flag and n == 12 and reason == "offline"
    val options = Array(Some(([], [1])), None, Some(([true], [])))
    assert options[2] == Some(([true], []))
    val first = choose(Some(([], [1])), Some(([true], [])))
    assert first == Some(([], [1]))
    val result = choose(Ok(5), Err("error"))
    assert result == Ok(5)
example(true)
example(false)
function shadow():
    val Some: (Int) -> Int effects [] = x => x + 1
    val values = [Some(1), Some(2)]
    assert values == [2, 3]
shadow()
function nested(flag: Bool):
    val choice = if flag:
        val x = 1
        Some(([], [x]))
    else:
        match flag:
            case true:
                None
            case false:
                val x = true
                Some(([x], []))
    if flag:
        assert choice == Some(([], [1]))
    else:
        assert choice == Some(([true], []))
nested(true)
nested(false)
"""
    partial_result = """function left[A, B](a: Result[A, B], b: Result[A, B]) -> Result[A, B]:
    ignore b
    return a
val x = left::[UInt[8]](Ok(5), Err("bad"))
assert x == Ok(5)
"""
    variants += partial_result
    rejected(partial_result.replace("Ok(5)", "Ok(256)"), "E_LITERAL", "UInt[8]", "4:28")
    # Fields nested under lists, tuples, records and other generic enums.
    structured = """enum Batch[A, B]:
    Empty
    Items(values: List[A], label: Text)
    Pair(value: (A, B))
    Detail(value: B)
    History(values: Array[A, 2])
    Named(data: record(first: A, second: B))
    Extra(data: Option[B])
function advance(inout n: Int, x: Int) -> Int:
    n = n * 10 + x
    return x
function pick[T](a: T, b: T) -> T:
    return a
function structured_run(flag: Bool):
    var n = 0
    val batch = [Items([[advance(inout n, 1)]], "a"), Named(record(second = [advance(inout n, 2)], first = [])), Pair(([advance(inout n, 3)], []))]
    assert n == 123
    assert batch[2] == Pair(([3], []))
    val small: UInt[8] = 4
    val xs = [small]
    val a = if flag:
        Items(xs, "b")
    else:
        Detail(true)
    val typed: Batch[UInt[8], Bool] = a
    if flag:
        assert typed == Items([4], "b")
    else:
        assert typed == Detail(true)
    val b = pick(History(Array([], [1])), Named(record(second = [true], first = [])))
    assert b == History(Array([], [1]))
    val c = [Extra(None), Items([2], "c"), Detail(false)]
    assert c[0] == Extra(None)
    val d = [Items([1], "d"), Extra(Some("ok")), Empty]
    assert d[1] == Extra(Some("ok"))
structured_run(true)
structured_run(false)
enum Packet[A, B]:
    Optional(value: Option[A])
    Metadata(value: B)
val packets = [Optional(Some(([], [1]))), Metadata("x"), Optional(Some(([true], [])))]
assert packets[1] == Metadata("x")
"""
    variants += structured
    schema = structured.split("function advance")[0]
    rejected(schema + 'ignore [Items([], "x"), Detail(true)]\n', "E_INFER", "expected type")
    rejected(schema + "ignore [Items([true], 3), Detail(false)]\n", "E_TYPE", "expected Text")
    rejected(schema + 'ignore [Items([true], "a"), Pair((3, false))]\n', "E_TYPE", "Bool")
    rejected(schema + 'ignore [History(Array(1)), Detail(true)]\n', "E_TYPE", "Array")
    src.write_text(variants)
    for mode in ("start", "start-jit"):
        subprocess.run([cli, mode, src], check=True, timeout=30)
    subprocess.run([cli, "build", src, app], check=True, timeout=30)
    subprocess.run([app], check=True, timeout=30)
    rejected("ignore [Some([]), None]\n", "E_INFER", "empty List")
    rejected("ignore [Ok(1), Ok(2)]\n", "E_INFER", "generic parameter 'E'")
    rejected("ignore [Ok(true), Err(2), Ok(3)]\n", "E_TYPE", "Bool")
    rejected("val values = [Ok(1), Err(false)]\n", "E_MUST_USE", "values")
    rejected("ignore [Some(missing = 1), None]\n", "E_ARGUMENT", "missing")

    inspect = """:type [([], [1]), ([true], [])]
:type [record(a = [], b = ["x"]), record(b = [], a = [true])]
:type [[[],[]],[[1],[]]]
:type Array([], [1,2])
:type [None, Some("ok")]
:type [[], []]
:type [[], [3], []]
val xs = [([], [1]), ([true], [])]
xs[0]
xs[1]
:quit
"""
    for options in ([], ["--jit"]):
        result = subprocess.run([cli, "repl", *options], input=inspect, capture_output=True,
                                text=True, timeout=20)
        assert result.returncode == 1 and result.stderr.count("error[") == 1, result
        assert "error[E_INFER]" in result.stderr and "<repl:6>:1:2" in result.stderr, result
        assert result.stdout.splitlines() == [
            "List[(List[Bool], List[Int])]", "List[record(a: List[Bool], b: List[Text])]",
            "List[List[List[Int]]]", "Array[List[Int], 2]", "List[Option[Text]]",
            "List[List[Int]]", "([], [1])", "([true], [])",
        ], result

    # Three rows, two independently inferred positions. Each position
    # has at least one typed element, possibly in the last row only.
    commands = ["function select_three[T](a: T, b: T, c: T) -> T:\n    return a\n"]
    expected_types = []
    # Report only the parameters that the entire group could not
    # supply, including when a default-only constructor comes first.
    group_source = """struct Group[A, B]:
    left: List[A] = []
    right: List[B] = []
"""
    for order in (False, True):
        for ctor in ("Group", "Group.try_create"):
            for field, literal, slot, known in [
                ("left", '"x"', "B", "Group[Text, B]"),
                ("right", "true", "A", "Group[A, Bool]"),
            ]:
                pair = [f"{ctor}()", f"{ctor}({field} = [{literal}])"]
                if order:
                    pair.reverse()
                pattern = known if ctor == "Group" else f"Result[{known}, ConstructionError]"
                error = rejected(group_source + "ignore [" + ", ".join(pair) + "]\n",
                                 "E_INFER", f"generic parameter '{slot}' of Group", "4:9")
                assert f"expected type matching {pattern}" in error, error
    rejected(group_source + "ignore [Group(), Group()]\n", "E_INFER",
             "generic parameters 'A', 'B' of Group", "4:9")
    rejected(group_source + 'ignore [Group(left = ["a"], right = []), Group()]\n',
             "E_INFER", "Group[Text, B]", "4:37")
    for expression, pattern in [
        ("Some([])", "Option[List[...]]"),
        ("[Some([]), None]", "Option[List[...]]"),
        ("[None, Some(Array())]", "Option[Array[..., 0]]"),
        ("[Ok(1), Ok(2)]", "Result[Int, E]"),
        ("[Err(false), Err(true)]", "Result[T, Bool]"),
    ]:
        rejected(f"ignore {expression}\n", "E_INFER", f"expected type matching {pattern}")
    for expression, role in [("Ok(1)", "error"), ("Err(false)", "success"),
                             ("[Ok(1), Ok(2)]", "error"), ("[Err(1), Err(2)]", "success")]:
        rejected(f"ignore {expression}\n", "E_INFER", f"of Result ({role} type)")
    recovery = group_source + """
:type [Group(), Group(left = ["x"])]
:type [Group(), Group(left = ["x"], right = [1])]
:type [Group(), Group(right = [true])]
:type [Group(), Group(left = [false], right = [true])]
:quit
"""
    for mode in ([], ["--jit"]):
        result = subprocess.run([cli, "repl", *mode], input=recovery, capture_output=True,
                                text=True, timeout=30)
        assert result.returncode == 1 and result.stderr.count("error[E_INFER]") == 2, result
        assert "Group[Text, B]" in result.stderr and "Group[A, Bool]" in result.stderr, result
        assert result.stdout.splitlines() == ["List[Group[Text, Int]]", "List[Group[Bool, Bool]]"], result
    # Defaults contribute no type information. Every parameter has at
    # least one explicit source, possibly only in the last constructor.
    commands.append(group_source + "\n")
    for left_mask, right_mask in product(range(1, 8), repeat=2):
        fields = []
        for i in range(3):
            args = []
            if left_mask & (1 << i):
                args.append("left = [true]")
            if right_mask & (1 << i):
                args.append("right = [1]")
            fields.append(", ".join(reversed(args) if i == 1 else args))
        for ctor, item in (("Group", "Group[Bool, Int]"),
                           ("Group.try_create", "Result[Group[Bool, Int], ConstructionError]")):
            calls = [f"{ctor}({args})" for args in fields]
            commands.extend([":type [" + ", ".join(calls) + "]",
                             ":type Array(" + ", ".join(reversed(calls)) + ")"])
            expected_types.extend([f"List[{item}]", f"Array[{item}, 3]"])
    commands.append(schema + "\n")
    for left_mask, right_mask in product(range(1, 8), repeat=2):
        left = ["[true]" if left_mask & (1 << i) else "[]" for i in range(3)]
        right = ["[1]" if right_mask & (1 << i) else "[]" for i in range(3)]
        leaves = [f"Pair(({left[0]}, {right[0]}))",
                  f"Named(record(second = {right[1]}, first = {left[1]}))",
                  f'Items([{left[2]}], "last")', f"Detail({right[2]})"]
        for sequence in (leaves, reversed(leaves)):
            commands.append(":type [" + ", ".join(sequence) + "]")
            expected_types.append("List[Batch[List[Bool], List[Int]]]")
    for left_mask, right_mask in product(range(1, 8), repeat=2):
        for record in (False, True):
            rows = []
            for i in range(3):
                left = "[true]" if left_mask & (1 << i) else "[]"
                right = "[1]" if right_mask & (1 << i) else "[]"
                if record:
                    fields = [f"a = {left}", f"b = {right}"]
                    if i == 1:
                        fields.reverse()
                    rows.append("record(" + ", ".join(fields) + ")")
                else:
                    rows.append(f"({left}, {right})")
            item = "record(a: List[Bool], b: List[Int])" if record else "(List[Bool], List[Int])"
            commands.extend([
                f":type [Some({rows[0]}), Option.None, Option.Some({rows[1]}), Some({rows[2]})]",
                f":type Array(Err(false), Ok({rows[2]}), Ok({rows[1]}), Ok({rows[0]}))",
                f":type [Some(Ok({rows[1]})), None, Some(Err(false)), Some(Ok({rows[0]})), Some(Ok({rows[2]}))]",
            ])
            expected_types.extend([f"List[Option[{item}]]", f"Array[Result[{item}, Bool], 4]",
                                   f"List[Option[Result[{item}, Bool]]]"])
            body = ", ".join(rows)
            commands.extend([f":type select_three({body})",
                             f":type select_three(c = {rows[2]}, a = {rows[0]}, b = {rows[1]})"])
            expected_types.extend([item, item])
            commands.extend([f":type [{body}]", f":type Array({body})"])
            expected_types.extend([f"List[{item}]", f"Array[{item}, 3]"])
            # Use identical shapes in value-producing branches. The chosen
            # branch alone need not contain enough information to type it.
            commands.extend([
                f"val result = if false:\n    {rows[0]}\nelif true:\n    {rows[1]}\nelse:\n    {rows[2]}\n",
                ":type result", ":drop result",
                f"val result = match 2:\n    case 0:\n        {rows[0]}\n    case 1:\n        {rows[1]}"
                f"\n    case _:\n        {rows[2]}\n",
                ":type result", ":drop result",
            ])
            commands.extend([
                f"val result = if false:\n    {rows[0]}\nelse:\n    match true:"
                f"\n        case true:\n            {rows[1]}\n        case false:\n            {rows[2]}\n",
                ":type result", ":drop result",
                f"val result = match true:\n    case true:\n        if false:\n            {rows[0]}"
                f"\n        else:\n            {rows[1]}\n    case false:\n        {rows[2]}\n",
                ":type result", ":drop result",
            ])
            expected_types.extend([item] * 4)
    # A call may supply the type or need the combined type of both arms.
    # Check both directions with the call before and after the nested match.
    commands.append("function keep[T](item: T) -> T:\n    return item\n")
    for left, right in product(range(1, 4), repeat=2):
        for record, complete, leading in product((False, True), repeat=3):
            def pair(a, b):
                x = "[true]" if a else "[]"
                y = "[1]" if b else "[]"
                return f"record(a = {x}, b = {y})" if record else f"({x}, {y})"

            call = f"keep({pair(complete, complete)})"
            # With a complete call, allow either field to be empty in both arms.
            a, b = (left - 1, right - 1) if complete else (left, right)
            arms = [pair(a & bit, b & bit) for bit in (1, 2)]
            block = (f"match true:\n        case true:\n            {arms[0]}"
                     f"\n        case false:\n            {arms[1]}")
            first, last = (call, block) if leading else (block, call)
            commands.extend([f"val result = if true:\n    {first}\nelse:\n    {last}\n",
                             ":type result", ":drop result"])
            expected_types.append("record(a: List[Bool], b: List[Int])" if record
                                  else "(List[Bool], List[Int])")
    # Numeric defaults must not win over a concrete value in either order.
    for i, (kind, lit) in enumerate([("UInt[8]", "255"), ("Int[16]", "-32768"), ("Float[32]", "1.25")]):
        n = f"number{i}"
        commands.extend([f"val {n}: {kind} = {lit}", f"val xs{i} = [{n}]",
                         f"val pair{i} = ({n}, [{n}])", f"val arr{i} = Array({n})"])
        for raw, typed, item in [
            (lit, n, kind),
            (f"[{lit}]", f"xs{i}", f"List[{kind}]"),
            (f"keep([{lit}])", f"[{n}, {lit}]", f"List[{kind}]"),
            (f"[{lit}]", f"keep([{lit}, {n}])", f"List[{kind}]"),
            (f"keep(Array({lit}, {lit}))", f"Array({n}, {lit})", f"Array[{kind}, 2]"),
            (f"Array({lit}, {lit})", f"keep(Array({lit}, {n}))", f"Array[{kind}, 2]"),
            (f"keep([{lit}])", f"xs{i}", f"List[{kind}]"),
            (f"({lit}, [{lit}])", f"pair{i}", f"({kind}, List[{kind}])"),
            (f"Array({lit})", f"arr{i}", f"Array[{kind}, 1]"),
        ]:
            for x, y in ((raw, typed), (typed, raw)):
                commands.append(f":type select_three({x}, {y}, {x})")
                expected_types.append(item)
                commands.extend([f":type [{x}, {y}]", f":type Array({x}, {y})",
                                 f"val result = if true:\n    {x}\nelse:\n    {y}\n",
                                 ":type result", ":drop result"])
                expected_types.extend([f"List[{item}]", f"Array[{item}, 2]", item])
    for options in ([], ["--jit"]):
        result = subprocess.run([cli, "repl", *options], input="\n".join(commands) + "\n",
                                capture_output=True, text=True, timeout=30)
        assert not result.returncode and not result.stderr and result.stdout.splitlines() == expected_types, result
