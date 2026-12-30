"""Module constants are values in all execution modes, including the REPL."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*cmd, error=None, output="", stdin=""):
    p = subprocess.run(cmd, text=True, capture_output=True, input=stdin, timeout=30)
    assert p.returncode == int(error is not None) and p.stdout == output, p
    assert (f"error[{error}]" in p.stderr if error else not p.stderr), p
    return p.stderr


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    src = root / "main.lsyn"
    binary = root / "app"
    (root / "values.lsyn").write_text('''module values
public const N: Int = K * 2
const K = 1 + 2 * 3
public const LABEL = "ёж"
''')
    src.write_text('''from values import N as imported
import values as v
const ANSWER = imported + v.N * 2
const MESSAGE = f"{v.LABEL}={ANSWER}"
const LETTERS = WORD.scalar_length()
const WORD = "é🌳"
const UTF8 = WORD.encode_utf8()
const BYTES = UTF8.byte_length()
const PREFIX = WORD[:2]
const FIRST = WORD[0]
const LAST_BYTE = UTF8[BYTES - 1]
const IMPORT_SIZE = v.LABEL.encode_utf8().byte_length()
const EMPTY = "".is_empty() and b"".is_empty()
const SKIP = true or (WORD[42] == FIRST)
const DATA = b"abc"
const HALF: Float[64] = 1.0 / 2.0
const OK = true or (1 // 0 == 0)
function local(ANSWER: Int) -> Int:
    return ANSWER
val const = 1
assert local(const) == 1
assert ANSWER == 42
assert MESSAGE == "ёж=42"
assert v.LABEL.scalar_length() == 2
assert DATA.byte_length() == 3
assert LETTERS == 3 and BYTES == 7
assert PREFIX == "é" and FIRST == "e"[0]
assert LAST_BYTE == 179 and IMPORT_SIZE == 4
assert EMPTY and SKIP
assert HALF == 0.5
assert OK
''')
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, binary)
    run(binary)

    # Fixed array extents resolve in the file that contains the type,
    # including explicit type arguments with identical spelling.
    for module, size in (("shorter", 2), ("longer", 5)):
        (root / f"{module}.lsyn").write_text(f'''module {module}
const WIDTH = {size}
function identity[T](x: T) -> T:
    return x
public function row() -> Array[Int, WIDTH]:
    return identity::[Array[Int, WIDTH]](array.fill(9, WIDTH))
''')
    src.write_text('''import shorter
import longer
from values import N as imported
import values as v
struct Shape:
    x: Int
extend Shape:
    function count(self: Self) -> Int:
        val row: Array[Int, SAMPLE] = array.fill(self.x, SAMPLE)
        return row[0]
type Table = Array[Int, COUNT]
const COUNT = Shape(4).count()
const SAMPLE = 2
val table: Table = array.fill(0, COUNT)
assert table.length() == 4
type Row = Array[UInt[8], WIDTH]
struct Frame:
    rows: Array[Row, HEIGHT]
const WIDTH: UInt[64] = 3
const HEIGHT = height()
function height() -> Int:
    return 2
function repeat[T](x: T) -> Array[T, WIDTH]:
    return array.fill(x, WIDTH)
const ZERO = 0
const ROW: Row = Array::[UInt[8], WIDTH](1, 2, 3)
val frame = Frame(Array(ROW, repeat(7 as UInt[8])))
assert frame.rows[1][2] == 7
val data: Array[Int, v.N] = array.fill(1, imported)
val other: Array[Int, imported] = data
assert other.length() == 14
val empty: Array[Int, ZERO] = array.fill(1, ZERO)
assert empty.length() == 0
function identity[T](x: T) -> T:
    return x
assert identity::[Array[Int, v.N]](other) == data
assert identity::[Array[UInt[8], WIDTH]](ROW) == ROW
assert shorter.row().length() == 2
assert longer.row().length() == 5
''')
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", "-O2", src, binary)
    run(binary)

    # Same source offsets in two files must resolve independently.
    for module, size in (("left", 2), ("west", 3)):
        (root / f"{module}.lsyn").write_text(f'''module {module}
public const W = {size}
public function zeros() -> Array[Int, W * 2]:
    return array.fill(0, W * 2)
''')
    src.write_text('''import left
import west
from west import W as H
const WIDTH = 3
const HEIGHT = 2
type Pixels = Array[UInt[8], WIDTH * HEIGHT]
function cells(w: Int, h: Int) -> Int:
    return w * h
function repeat[T](value: T) -> Array[T, cells(WIDTH, HEIGHT)]:
    return array.fill(value, WIDTH * HEIGHT)
val pixels: Pixels = repeat(4 as UInt[8])
assert pixels.length() == 6
val empty: Array[Int, WIDTH - 3] = array.fill(0, 0)
assert empty.length() == 0
val values = Array::[Int, 1 + 2](1, 2, 3)
assert values.length() == 3
val other: Array[Int, (WIDTH + 1) * HEIGHT // 2,] = array.fill(0, 4)
assert other.length() == 4
val short: Array[Int, left.W * 2] = left.zeros()
val longer: Array[Int, H * 2] = west.zeros()
assert short.length() == 4 and longer.length() == 6
const PAIR: Array[Int, 2 * 1] = Array::[Int, 1 + 1](1, 2)
assert PAIR[1] == 2
type Nested = Array[UInt[8], Array::[Int, 2 * 2](1, 2, 3, 4).length()]
val nested: Nested = Array(3, 1, 4, 1)
assert nested.length() == 4
''')
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", "-O2", src, binary)
    run(binary)

    for code, source in [
        ("E_ARGUMENT", "type Row = Array[Int, 1 - 2]"),
        ("E_TYPE", "type Row = Array[Int, 2 < 3]"),
        ("E_LIMIT", "type Row = Array[Int, 4294967295 + 1]"),
        ("E_DIVIDE_ZERO", "type Row = Array[Int, 1 // 0]"),
        ("E_CONST", 'type Row = Array[Int, console.write_line("never")]'),
        ("E_CONST", "function f(n: Int) -> Array[Int, n + 1]:\n    return Array(1, 2)"),
        ("E_CONST_CYCLE", "const N = Array::[Int, N + 1](1)"),
        ("E_NAME", "val N = 2\ntype Row = Array[Int, N]"),
        ("E_NAME", "type Row = Array[Int, UNKNOWN]"),
        ("E_VISIBILITY", "import values as v\ntype Row = Array[Int, v.K]"),
        ("E_TYPE", "const N = true\ntype Row = Array[Int, N]"),
        ("E_ARGUMENT", "const N = -1\ntype Row = Array[Int, N]"),
        ("E_LIMIT", "const N = 4294967296\ntype Row = Array[Int, N]"),
        ("E_ARGUMENT", "const N = 3\nval a: Array[Int, N] = Array(1, 2)"),
        ("E_CONST_CYCLE", "const N: Array[Int, N] = Array(1)"),
        ("E_CONST_CYCLE", "type Row = Array[Int, N]\nconst N = size()\n"
                          "function size() -> Int:\n    val a: Array[Int, N] = Array(1)\n    return 1"),
        ("E_CONST_CYCLE", "const A = A"),
        ("E_CONST_CYCLE", "const A = B.scalar_length()\nconst B = A"),
        ("E_ARGUMENT", 'const A = "x".byte_length(1)'),
        ("E_NAME", 'const A = b"x".scalar_length()'),
        ("E_INDEX", 'const A = "ёж"[0:4]'),
        ("E_SLICE", 'const A = "ёж"[::0]'),
        ("E_CONST", 'const A = console.write_line("never").is_empty()'),
        ("E_CONST_CYCLE", "const A = B\nconst B = C\nconst C = A"),
        ("E_CONST", 'const A = console.write_line("never")'),
        ("E_NAME", "const A = 1\nconst A = 2"),
        ("E_NAME", "const A = 1\nfunction A() -> Int:\n    return 1"),
        ("E_TYPE", "const A = 42\nignore A()"),
        ("E_TYPE", "const A = 42\nconst B: Bool = A"),
        ("E_TYPE", "const A = 42\nconst B: UInt[8] = A"),
        ("E_NAME", "const A = 1\nval A = 2"),
        ("E_OVERFLOW", "const A: UInt[8] = 255\nconst B = A + 1"),
        ("E_MUTABILITY", "const A = 1\nA += 1"),
        ("E_ACCESS", "const A = 1\nfunction inc(inout x: Int):\n    x += 1\ninc(inout A)"),
        ("E_VISIBILITY", "from values import K\nignore K"),
    ]:
        src.write_text(source + "\n")
        diagnostic = run(cli, "check", src, error=code)
        assert "<Array length " not in diagnostic, diagnostic
        if "1 // 0" in source:
            assert "while evaluating Array length" in diagnostic, diagnostic
        if "C = A" in source:
            for name in "ABC":
                assert f"constant '{name}' declared here" in diagnostic, diagnostic

    src.write_text("".join(f"const K{i} = K{i+1}\n" for i in range(1500)) +
                   "const K1500 = 5\nassert K0 == 5\n")
    run(cli, "start", src)
    for flags in ([], ["--jit"]):
        run(cli, "repl", *flags, stdin="const N = 2\ntype Row = Array[Int, N + 1]\n"
            "val r: Row = Array(1, 2, 3)\n:type r\n:type Array::[Int, 1 + 1](1, 2)\n",
            output="Array[Int, 3]\nArray[Int, 2]\n")
        run(cli, "repl", *flags, stdin="const W = 3\nval a: Array[Int, W] = array.fill(4, W)\n:type a\n",
            output="Array[Int, 3]\n")
        run(cli, "repl", *flags, stdin='const S = "猫🌳"\nconst N = S.scalar_length()\nN\n', output="2\n")
        run(cli, "repl", *flags, stdin="const A = 6\nconst BAD = 1 // 0\nconst BAD = A * 7\nBAD\n",
            error="E_DIVIDE_ZERO", output="42\n")
        run(cli, "repl", *flags, stdin="const A = 1\nval A = 2\nA\n",
            error="E_NAME", output="1\n")
        run(cli, "repl", *flags, stdin="val A = 2\nconst A = 1\nA\n",
            error="E_NAME", output="2\n")
        run(cli, "repl", *flags, stdin="const A = 42\n:type A\n:reset\nA\n",
            error="E_NAME", output="Int\n")

    # Keep the complete parser-delimited source, including nested blocks,
    # without copying the following comment or exposing a private declaration.
    (root / "help_values.lsyn").write_bytes("""module help_values
## Первая строка.
## Вторая строка.
public const MAX: Int = if true:
    6 * 7
else:
    0

## Private documentation
const HIDDEN = 5
public const OTHER = (
    "ёж" # note
)
""".replace("\n", "\r\n").encode())
    page = "const MAX: Int = if true:\n    6 * 7\nelse:\n    0\nПервая строка.\nВторая строка.\n"
    for flags in ([], ["--jit"]):
        run(cli, "repl", *flags, "--root", root, stdin="""import help_values as v
from help_values import MAX as limit
:complete :help v.
:complete :help lim
:help limit
:help v.MAX
:help v.OTHER
:help v.HIDDEN
""", error="E_VISIBILITY", output="MAX\nOTHER\nlimit\n" + page * 2 + 'const OTHER = (\n    "ёж" # note\n)\n')
        run(cli, "repl", *flags, stdin="""## Local docs
const TOTAL = (
    2 + 3
)

:complete :help TOT
:help TOTAL
## Discard me

const NEXT = TOTAL * 2 # unrelated
:help NEXT
## Function docs
function twice(x: Int) -> Int:
    return x * 2

:help twice
## Ignore before command
:help NEXT
:reset
:help TOTAL
""", error="E_NAME", output="""TOTAL
const TOTAL = (
    2 + 3
)
Local docs
const NEXT = TOTAL * 2
function twice(x: Int) -> Int:
Function docs
const NEXT = TOTAL * 2
""")
        run(cli, "repl", *flags, stdin="## Bad\nconst X = 1 // 0\nconst X = 42\n:help X\n",
            error="E_DIVIDE_ZERO", output="const X = 42\n")
        invalid = subprocess.run([cli, "repl", *flags], input=b"## \xff\n:quit\n",
                                 capture_output=True, timeout=10)
        assert invalid.returncode == 1 and b"error[E_LITERAL]" in invalid.stderr, invalid

    # Constants and contracts can refer forward, including through a type
    # alias, arithmetic, a qualified module, or an import with a local name.
    (root / "limits.lsyn").write_text("""module limits
public const MAX = BASE + 1
const BASE = 1
public const READY = true
""")
    contracts = """import limits as cfg
from limits import MAX as TOP
const value = 99
const low = 20
struct Tag:
    name: Text
    active: Bool
    low: Int
    invariant name.scalar_length() <= cfg.MAX and active == cfg.READY and low <= TOP
    invariant MIN <= low and name.byte_length() <= CAPACITY

distinct type Code = Int where MIN <= value and value <= TOP + 1
const CAPACITY: Size = "猫猫".byte_length()
type Size = UInt[64]
const MIN = 1

ignore Tag("猫猫", true, 1)
ignore Code(3)
assert match Tag.try_create("abc", true, 2):
    case Err(ConstructionError.InvariantViolation):
        true
    case Ok(_) | Err(_):
        false
assert match Tag.try_create("猫", false, 1):
    case Err(ConstructionError.InvariantViolation):
        true
    case Ok(_) | Err(_):
        false
"""
    src.write_text(contracts)
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, binary)
    run(binary)
    src.write_text(contracts.replace("cfg.MAX", "cfg.BASE"))
    run(cli, "check", src, error="E_VISIBILITY")
    src.write_text(contracts.replace("ignore Code(3)", "ignore Code(4)"))
    run(cli, "start", src, error="E_CONSTRAINT")
    src.write_text('const LIMIT = "two"\nstruct Tag:\n    n: Int\n    invariant n <= LIMIT\n')
    run(cli, "check", src, error="E_TYPE")
    src.write_text("distinct type Code = Int where value <= LIMIT\nconst LIMIT = (2 as Code) as Int\n")
    cycle = run(cli, "check", src, error="E_CONST_CYCLE")
    assert "type 'Code' declared here" in cycle and "constant 'LIMIT' declared here" in cycle, cycle
    src.write_text('extend Text:\n    function is_empty(self: Self) -> Bool:\n        return false\nconst OK = "".is_empty()\nassert not OK\n')
    run(cli, "start", src)
    # Cross back and forth between types and constants without using the
    # host stack for the declaration chain.
    src.write_text("".join(f"distinct type T{i} = Int where value <= K{i}\n"
                           f"const K{i} = (1 as T{i+1}) as Int\n" for i in range(600)) +
                   "distinct type T600 = Int where value <= 1\nignore T0(1)\n")
    run(cli, "start", src)
    # Bounds are exact integers even when built from a sequence of shifts.
    masks = """const BITS = 4
distinct type Code = Int where value >= 0 and value < (1 << BITS)
struct Flags:
    mask: Int
    invariant mask <= ((((1 << BITS) - 1) & (~0 ^ 0)) | 0)
    invariant mask >= (8 >> 3)
ignore Code(15)
ignore Flags(15)
"""
    src.write_text(masks)
    run(cli, "start", src)
    for name in ("Code", "Flags"):
        src.write_text(masks.replace(name + "(15)", name + "(16)"))
        run(cli, "start", src, error="E_CONSTRAINT" if name == "Code" else "E_INVARIANT")
    src.write_text(masks.replace("BITS = 4", "BITS = -1"))
    run(cli, "check", src, error="E_SHIFT")
    bound = "(1 + " * 330 + "BASE" + ")" * 330
    src.write_text(f"const BASE = 1\ndistinct type Id = Int where value <= {bound}\n"
                   f"struct Limits:\n    x: Int\n    invariant x <= {bound}\n"
                   "ignore Limits(331)\nignore Id(331)\n")
    run(cli, "start", src)

    # Compile-time calls use ordinary lexical resolution, including across
    # module boundaries, and share the runtime's arithmetic and contracts.
    (root / "maths.lsyn").write_text("""module maths
public function scale(n: Int, factor: Int = SCALE) -> Int:
    return mul(n, factor)
function mul(x: Int, y: Int) -> Int:
    return x * y
const SCALE = 7
""")
    calls = """import maths as m
from maths import scale as times
const ANSWER = m.scale(factorial(3))
const OTHER = times(factor = 6, n = 7)
const COPY = identity(COPY_BASE)
const LENGTH = length()
const COUNT = count(6)
const FLAG = even(6)
const N = byte_length()
const COPY_BASE = 42
const WORD = "ёж"
distinct type Code = Int where value <= ANSWER
function identity(COPY: Int) -> Int:
    return COPY
function byte_length() -> Int:
    return 3
function factorial(n: Int) -> Int:
    if n <= 1:
        return 1
    return n * factorial(n - 1)
function count(n: Int) -> Int:
    var i = 0
    while i < n:
        i += 1
    return i
function even(n: Int) -> Bool:
    if n == 0:
        return true
    return odd(n - 1)
function odd(n: Int) -> Bool:
    if n == 0:
        return false
    return even(n - 1)
function length() -> UInt[64]:
    return WORD.scalar_length()
assert ANSWER == 42 and OTHER == 42 and COPY == 42
assert COUNT == 6 and LENGTH == 2 and FLAG and N == 3
ignore Code(42)
"""
    src.write_text(calls)
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, binary)
    run(binary)
    src.write_text(calls.replace("m.scale(", "m.mul("))
    run(cli, "check", src, error="E_VISIBILITY")
    for code, source in [
        ("E_CONST_CYCLE", "const K = f()\nfunction f() -> Int:\n    return K"),
        ("E_CONST_CYCLE", "distinct type Id = Int where value <= K\nconst K = f()\n"
                          "function f(x: Id = 1 as Id) -> Int:\n    return x as Int"),
        ("E_DIVIDE_ZERO", "const K = f(1)\nfunction f(x: Int) -> Int:\n    return 1 // (x - 1)"),
        ("E_LIMIT", "const K = f()\nfunction f() -> Int:\n    return f()"),
        ("E_LIMIT", "const K = f()\nfunction f() -> Int:\n    while true:\n        continue"),
    ]:
        src.write_text(source + "\n")
        run(cli, "check", src, error=code)
    path = root / "forbidden.txt"
    effects = f'''function noisy() -> Int:
    ignore files.write_text("{path}", "never")
    return 3
function wrapper() -> Int:
    return noisy()
function choose(n: Int = noisy()) -> Int:
    return n
'''
    for call in ("wrapper()", "true or (wrapper() == 3)", "choose()"):
        src.write_text((effects if call == "choose()" else effects.split("function choose")[0]) +
                       f"const ANSWER = {call}\n")
        error = run(cli, "check", src, error="E_EFFECT")
        assert "noisy" in error and not path.exists(), error
    src.write_text(effects.replace("n: Int = noisy()", "n: Int = ANSWER") +
                   "const ANSWER = choose(42)\nassert ANSWER == 42\n")
    run(cli, "start", src)
    assert not path.exists()
    for flags in ([], ["--jit"]):
        run(cli, "repl", *flags, stdin="function twice(x: Int) -> Int:\n    return x * 2\n\n"
            "const ANSWER = twice(21)\nANSWER\n", output="42\n")

    # Checking a body must preserve contracts. The interpreter still skips
    # a failing call on an untaken branch after the effect check.
    positive = """function positive(n: Int) -> Int:
    requires n > 0
    ensures result > 0
    return n
"""
    src.write_text(positive + "const GOOD = true or (positive(0) == 0)\nassert GOOD\n")
    run(cli, "start", src)
    src.write_text(positive + "const BAD = positive(0)\n")
    msg = run(cli, "check", src, error="E_PRECONDITION")
    assert "requires" in msg and "while evaluating constant 'BAD'" in msg and "positive(0)" in msg, msg
    src.write_text(positive.replace("return n", "return 0") + "const BAD = positive(1)\n")
    run(cli, "check", src, error="E_POSTCONDITION")

    # Discover a long chain through lexical resolution, including a forward
    # reference on every edge, without recursively evaluating declarations.
    src.write_text("".join(f"const N{i} = read{i}()\nfunction read{i}() -> Int:\n"
                           f"    return N{i+1} + 1\n" for i in range(400)) +
                   "const N400 = 0\nassert N0 == 400\n")
    run(cli, "start", src)

    # The call consumes no runtime steps once folded. The same loop at
    # runtime exceeds the explicitly supplied application budget.
    workload = """function count(limit: Int) -> Int:
    var n = 0
    while n < limit:
        n += 1
    return n
const MANY = count(1000)
assert MANY == 1000
"""
    for mode in ("start", "start-jit"):
        src.write_text(workload)
        run(cli, mode, "--steps", "100", src)
        src.write_text(workload.replace("const MANY", "val MANY"))
        run(cli, mode, "--steps", "100", src, error="E_LIMIT")

    # Ordinary specialization and value construction also work in const.
    shapes = root / "shapes.lsyn"
    shapes.write_text("""module shapes
public function identity[T](x: T) -> T:
    return x
public function repeat[T](x: T, n: Int = 2) -> T:
    if n <= 0:
        return identity(x)
    return repeat(x, n - 1)
public struct Pair[T]:
    x: T
    y: T = x
public struct Tag:
    name: Text
    module size: UInt[64] = name.byte_length()
    invariant not name.is_empty() and name.byte_length() <= size
public const TAG = Tag("猫")
public const RGB: Array[UInt[8], 3] = Array(1, 2, 3)
""")
    products = """import shapes as s
from shapes import identity, Pair
const BOX = Pair(s.RGB)
const PAIR = (s.repeat("猫"), BOX.y[2])
const NAMES = ["a", PAIR[0]]
const SIZE = s.RGB.length()
const LABEL = s.Tag(NAMES[1])
const NAME = LABEL.name
const FIRST = PAIR[0]
const COLOUR = identity::[Byte](3)
type Byte = UInt[8]
const REC = record(name = s.TAG.name, count = SIZE)
const AGAIN = s.repeat(42)
const EMPTY: List[Int] = []
const MATRIX = identity(Array(Array(1, 2), Array(3, 4)))
const PAD = array.fill("猫", 3)
const COUNT = PAD.length()
const VALUE = PAD[1]
const FROM_FUNCTION = make_pair(WORD)
function make_pair[T](value: T) -> Pair[T]:
    return Pair(value)
const WORD = "hello"
assert FROM_FUNCTION.y == WORD
assert NAME == FIRST and NAME == REC.name
assert SIZE == 3 and REC.count == SIZE
assert s.RGB[1] == 2 and BOX.x[2] == COLOUR
assert NAMES.length() == 2 and EMPTY.is_empty()
assert MATRIX[1][0] == 3 and AGAIN == 42
assert COUNT == 3 and VALUE == NAME
var changed = NAMES
changed[0] = "b"
assert NAMES[0] == "a" and changed[0] == "b"
"""
    src.write_text(products)
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, binary)
    run(binary)
    for code, extra in [
        ("E_VISIBILITY", "const SECRET = s.TAG.size"),
        ("E_VISIBILITY", 'const BAD = s.Tag("x", 1)'),
        ("E_INVARIANT", 'const BAD = s.Tag("")'),
        ("E_TYPE", "const BAD = identity::[Bool](42)"),
        ("E_INDEX", "const BAD = s.RGB[3]"),
        ("E_CONST", "const BAD = AGAIN::[Int]"),
        ("E_CONST_CYCLE", "struct Cycle:\n    x: Int = BAD\nconst BAD = Cycle().x"),
        ("E_CONST_CYCLE", "const BAD = use(1)\nfunction use[T](x: T) -> Int:\n    return BAD"),
        ("E_CONST", "@noncopyable\nstruct Key:\n    id: Int\nconst BAD = (1, Key(42))"),
        ("E_EFFECT", 'const BAD = noisy(4)\nfunction noisy[T](x: T) -> T:\n'
                     '    ignore console.write_line("never")\n    return x'),
    ]:
        src.write_text(products + extra + "\n")
        run(cli, "check", src, error=code)
    for flags in ([], ["--jit"]):
        run(cli, "repl", *flags, stdin="function id[T](x: T) -> T:\n    return x\n\n"
            "const PAIR = id((42, true))\nPAIR[0]\n", output="42\n")

    # A missing declaration found after specializing a generic body must
    # restore the previous environment before retrying the same instance.
    src.write_text("""const RESULT = wrap::[Int](42)
function wrap[T](x: T) -> (T, Text):
    return (x, SUFFIX)
const SUFFIX = "!"
const SECOND = wrap(43)
assert RESULT[0] == 42 and SECOND[0] == 43
assert RESULT[1] == "!" and SECOND[1] == "!"
""")
    run(cli, "start", src)

    # Full method selection and interface checking, including constants
    # needed before the complete program signature table is available.
    methods = """interface Measured:
    function magnitude(self: Self) -> Int
struct Point:
    x: Int
impl Measured for Point:
    function magnitude(self: Self) -> Int:
        return self.x * SCALE
extend Point:
    function origin() -> Self:
        return Point(0)
    function shift(self: Self, by: Int = 1) -> Self:
        return Point(self.x + by)
    function attach[T](self: Self, value: T) -> (Int, T):
        return (self.x, value)
function read[T: Measured](x: T) -> Int:
    return x.magnitude()
const A = P.magnitude()
const B = read(P)
const C = Point.origin().shift(by = 21).magnitude()
const D = P.shift().magnitude()
const ATT = P.attach::[Bool](true)
const P = Point(21)
const SCALE = 2
assert A == 42 and B == A and C == A and D == 44
assert ATT[0] == 21 and ATT[1]
"""
    bounds = """distinct type Id = Int where value <= A and value <= B
struct Limit:
    x: Int
    invariant x <= C and x <= D
ignore Id(42)
ignore Limit(42)
"""
    for suffix in ("", bounds):
        src.write_text(methods + suffix)
        for mode in ("start", "start-jit"):
            run(cli, mode, src)
        run(cli, "build", src, binary)
        run(binary)
        src.write_text(methods.replace("const B = read(P)", "const B = read(3)") + suffix)
        run(cli, "check", src, error="E_INTERFACE")
        src.write_text(methods.replace("const SCALE = 2", "const SCALE = B") + suffix)
        run(cli, "check", src, error="E_CONST_CYCLE")
        src.write_text(methods.replace("return self.x * SCALE",
            'ignore console.write_line("never")\n        return self.x * SCALE') + suffix)
        run(cli, "check", src, error="E_EFFECT")
    src.write_text(methods + bounds.replace("Id(42)", "Id(43)"))
    run(cli, "start", src, error="E_CONSTRAINT")
    src.write_text(methods + bounds.replace("Limit(42)", "Limit(43)"))
    run(cli, "start", src, error="E_INVARIANT")

    # Unused interface methods still have to prove their promised effects.
    proof = """struct Box:
    n: Int
interface Read:
    function read(self: Self) -> Int:
        effects []
extend Box:
    function read(self: Self) -> Int:
        return 2
function accept[T: Read](x: T) -> Int:
    return 42
const N = accept(Box(3))
assert N == 42
"""
    generic_proof = proof.replace("struct Box:", "struct Box[T]:").replace(
        "extend Box:", "extend[T] Box[T]:").replace("n: Int", "n: T")
    for example in (proof, generic_proof):
        for suffix in ("", "distinct type Id = Int where value <= N\n"):
            src.write_text(example + suffix)
            run(cli, "start", src)
            src.write_text(example.replace("return 2", 'ignore console.write_line("never")\n        return 2') + suffix)
            run(cli, "check", src, error="E_EFFECT")

    (root / "units.lsyn").write_text("""module units
public struct Distance:
    value: Int
extend Distance:
    public function metres(self: Self) -> Int:
        return self.value * FACTOR
public const SHORT = Distance(2)
const FACTOR = 1000
""")
    imported = """import units as u
const METRES = u.SHORT.metres()
assert METRES == 2000
"""
    for suffix in ("", "distinct type Length = Int where value <= METRES\n"):
        src.write_text(imported + suffix)
        run(cli, "start", src)

    nested = """interface Readable:
    function read(self: Self) -> Int
struct Box[T]:
    value: T
extend[T: Readable] Box[T]:
    function read(self: Self) -> Int:
        return self.value.read()
extend Int:
    function read(self: Self) -> Int:
        return self
function choose[T: Readable](v: T) -> Int:
    return v.read()
const MAX = choose(Box(Box(42)))
assert MAX == 42
distinct type Id = Int where value <= MAX
"""
    src.write_text(nested)
    run(cli, "start", src)
    src.write_text(nested.replace("Box(Box(42))", "Box(Box(true))"))
    run(cli, "check", src, error="E_INTERFACE")

    # The synthetic root must check argument places before lowering an
    # inout receiver, just as a regular function body does.
    mutating = """struct Counter:
    var n: Int
extend Counter:
    function inc(inout self: Self) -> Int:
        self.n += 1
        return self.n
const C = Counter(0)
const N = C.inc()
"""
    for suffix in ("", "distinct type Index = Int where value <= N\n"):
        src.write_text(mutating + suffix)
        error = run(cli, "check", src, error="E_ACCESS")
        assert "mutable place" in error, error
    src.write_text(mutating.replace("const N = C.inc()", "var copy = C\nassert copy.inc() == 1\nassert C.n == 0"))
    run(cli, "start", src)
    # Local state inside a pure call is valid, including an inout method.
    src.write_text(mutating.replace("const N = C.inc()", """function next_count(c: Counter) -> Int:
    var copy = c
    return copy.inc()
const N = next_count(C)
assert N == 1 and C.n == 0"""))
    for mode in ("start", "start-jit"):
        run(cli, mode, src)

    # Enum constructors, value blocks and early type bounds share ordinary
    # lexical scopes, type hints, exhaustiveness and effect checking.
    variants = """enum Policy:
    Auto
    Fixed(n: Int)
const LIMIT = match CHOICE:
    case Fixed(n):
        n
    case Auto:
        DEFAULT
const CHOICE = Policy.Fixed(42)
const DEFAULT = 7
const OTHER: Policy = Auto
const VALUE = Some(LIMIT)
const ABSENT: Option[Int] = None
const GOOD: Result[Int, Text] = Ok(LIMIT)
const BAD: Result[Int, Text] = Err("bad")
const CODE = match GOOD:
    case Ok(val v) if v > 0:
        v
    case Ok(_) | Err(_):
        1 // 0
const OUT = match BAD:
    case Ok(_):
        "unexpected"
    case Err(message):
        message
const CHOSEN = if LIMIT > 0:
    VALUE
else:
    ABSENT
const ITEMS = do:
    val ITEMS = 6
    ITEMS * 7
const WIDTH: UInt[8] = if true:
    42
else:
    0
const PICKED = if true:
    255
else:
    WIDTH
const SAMPLE = Array(0, WIDTH, PICKED)
const VALIDATED: Array[UInt[8], 3] = SAMPLE
const CHECKED: Result[Int, Text] = if true:
    Ok(42)
else:
    Err("bad")
const FROM_OPTION = match Option::[Int].Some(42):
    case Some(n):
        n
    case None:
        0
assert LIMIT == 42 and ITEMS == LIMIT
assert CODE == 42 and OUT == "bad"
assert CHOSEN == Some(42) and WIDTH == 42
assert VALIDATED[2] == 255
assert ABSENT == Option::[Int].None
assert OTHER == Policy.Auto
assert CHECKED == GOOD
assert FROM_OPTION == LIMIT
"""
    bound = """distinct type Id = Int where value <= LIMIT and value <= CODE and value <= ITEMS
struct Capacity:
    size: Int
    invariant size <= FROM_OPTION
ignore Id(42)
ignore Capacity(42)
"""
    for suffix in ("", bound):
        src.write_text(variants + suffix)
        for mode in ("start", "start-jit"):
            run(cli, mode, src)
        run(cli, "build", src, binary)
        run(binary)
    for code, example in [
        ("E_INFER", "const A = None"),
        ("E_INFER", "const A = Ok(42)"),
        ("E_TYPE", 'const A: Option[Int] = Some("x")'),
        ("E_MATCH", "const A = match Some(1):\n    case Some(n):\n        n"),
        ("E_CONTROL", "const A = do:\n    return 3\n    0"),
        ("E_CONST_CYCLE", "const A = do:\n    val n = B\n    n\nconst B = A"),
        ("E_MUST_USE", "const A = do:\n    val r: Result[Int, Text] = Ok(1)\n    1"),
        ("E_EFFECT", 'const A = if false:\n    ignore console.write_line("never")\n    1\nelse:\n    2'),
        ("E_PROPAGATE", "const A = do:\n    val r: Result[Int, Text] = Ok(1)\n    r?"),
    ]:
        src.write_text(example + "\n")
        run(cli, "check", src, error=code)
    src.write_text("""enum First:
    Default
    Custom(n: Int)
enum Second:
    Default
    Custom(text: Text)
const A: First = Custom(42)
const B: Second = Default
const N = match A:
    case Custom(x):
        x
    case Default:
        0
assert N == 42
assert B == Second.Default
distinct type Code = Int where value <= N
""")
    run(cli, "start", src)
    (root / "policy.lsyn").write_text("""module policy
public enum Mode:
    Auto
    Fixed(amount: Int)
public const DEFAULT = Mode.Auto
""")
    imported_enum = """import policy as p
const A = p.Mode.Auto
const B = p.Mode.Fixed(42)
const N = match B:
    case p.Mode.Fixed(n):
        n
    case p.Mode.Auto:
        0
assert N == 42 and p.DEFAULT == A
"""
    for suffix in ("", "distinct type Id = Int where value <= N\n"):
        src.write_text(imported_enum + suffix)
        run(cli, "start", src)
    for flags in ([], ["--jit"]):
        run(cli, "repl", *flags, stdin="const N = match Some(42):\n    case Some(n):\n"
            "        n\n    case None:\n        0\n\nN\n", output="42\n")

    # Lambdas are local to the evaluator. Include their bodies and all
    # their dependencies in the checked module, including in early bounds.
    callbacks = """function apply(n: Int, f: (Int) -> Int effects []) -> Int:
    return f(n)
function twice(n: Int) -> Int:
    return n * 2
const ANSWER = apply(21, twice)
const OTHER = apply(40, x => x + OFFSET)
const CAPTURED = do:
    val delta = 2
    val change: (Int) -> Int effects [] = x => x + delta
    change(40)
const OFFSET = 2
assert ANSWER == 42 and OTHER == 42 and CAPTURED == 42
"""
    for suffix in ("", "distinct type Id = Int where value <= ANSWER and value <= OTHER and value <= CAPTURED\n"):
        src.write_text(callbacks + suffix)
        for mode in ("start", "start-jit"):
            run(cli, mode, src)
        src.write_text(callbacks.replace("return n * 2", 'ignore console.write_line("never")\n    return n * 2') + suffix)
        run(cli, "check", src, error="E_EFFECT")
        src.write_text(callbacks.replace("const OFFSET = 2", "const OFFSET = OTHER") + suffix)
        run(cli, "check", src, error="E_CONST_CYCLE")
    src.write_text("const F = do:\n    val inc: (Int) -> Int effects [] = n => n + 1\n    inc\n")
    run(cli, "check", src, error="E_CONST")

    # Keep the failing operation, callers and initializer in source order along the stack.
    nested = """function divide(n: Int) -> Int:
    return 42 // n
function outer(n: Int) -> Int:
    return divide(n)
const ANSWER = outer(0)
"""
    src.write_text(nested)
    for args in (("check", src), ("start", src), ("start-jit", src), ("build", src, binary)):
        msg = run(cli, *args, error="E_DIVIDE_ZERO")
        assert msg.index("main.lsyn:2:15") < msg.index("main.lsyn:4:12") < msg.index("main.lsyn:5:16"), msg
        assert msg.count("called from") == 1 and "while evaluating constant 'ANSWER'" in msg, msg
    msg = run(cli, "repl", stdin=nested.replace("\nfunction", "\n\nfunction").replace("\nconst", "\n\nconst"),
              error="E_DIVIDE_ZERO")
    assert "here: <repl:1>" in msg and "called from: <repl:2>" in msg and "'ANSWER': <repl:3>" in msg, msg
    (root / "values.lsyn").write_text("""module values
function divide(n: Int) -> Int:
    return 42 // n
public function outer[T](x: T, n: Int) -> (T, Int):
    return (x, divide(n))
""")
    src.write_text('import values as v\nconst ANSWER = v.outer("text", 0)\n')
    msg = run(cli, "check", src, error="E_DIVIDE_ZERO")
    assert "values.lsyn:3:15" in msg and "values.lsyn:5:16" in msg and "main.lsyn:2:16" in msg, msg
    assert "while evaluating constant 'main::ANSWER'" in msg, msg

    src.write_text("""function depth(n: Int) -> Int:
    if n == 0:
        return 42 // n
    return depth(n - 1)
const ROOT = ANSWER + 1
const ANSWER = depth(60)
""")
    compact = run(cli, "check", src, error="E_DIVIDE_ZERO")
    detailed = run(cli, "check", "--trace", src, error="E_DIVIDE_ZERO")
    assert compact.count("called from") == 1 and "(repeated)" in compact and "--trace" in compact
    assert detailed.count("called from") == 32 and detailed.count("older calls omitted") == 1
    for msg in (compact, detailed):
        assert "while evaluating constant 'ANSWER'" in msg and "required by constant 'ROOT'" in msg
    session = subprocess.run([cli, "check", "--session", src], input=":trace on\n:trace off\n:quit\n",
                             capture_output=True, timeout=30, text=True)
    assert session.returncode == 1 and session.stderr == compact + detailed + compact, session

    src.write_text("".join(f"const C{i} = C{i+1}\n" for i in range(60)) + "const C60 = 42 // 0\n")
    for flags, count in (((), 3), (("--trace",), 32)):
        msg = run(cli, "check", *flags, src, error="E_DIVIDE_ZERO")
        assert msg.count("required by constant") == count and msg.count("const C60 =") == 1, msg
        assert "required by constant 'C0' (intermediate dependencies omitted)" in msg, msg

    src.write_text("""struct Page:
    rows: Int
    invariant rows <= SIZE
const SIZE = scaled(1)
function scaled(n: Int) -> Int:
    return n * MULTIPLIER
const MULTIPLIER = 42 // 0
""")
    msg = run(cli, "check", src, error="E_DIVIDE_ZERO")
    assert "while evaluating constant 'MULTIPLIER'" in msg and "called from" not in msg, msg
    assert "required by constant 'SIZE'" in msg and "main.lsyn:6:16" in msg, msg
    assert "required by type 'Page'" in msg and "main.lsyn:3:23" in msg, msg

    # Pure std.text operations at compile time, including a Unicode CLI path.
    src.write_text('''from std import text

function config_name(arg: Text) -> Option[Text]:
    val path = match text.strip_prefix(arg, "--config="):
        case Some(value):
            value
        case None:
            return None
    return text.strip_suffix(path, ".json")

const PATH = "--config=проекты/ёж🌳.json"
const NAME = config_name(PATH)
assert text.ends_with(PATH, ".json")
assert NAME == Some("проекты/ёж🌳")
assert config_name("--config=.json") == Some("")
assert config_name("--config=dev.json.json") == Some("dev.json")
assert config_name("--config=dev.JSON") == None
assert config_name("--config=a") == None
assert config_name("--model=dev.json") == None
''')
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, binary)
    run(binary)

    # The rightmost separator must be selected during constant evaluation too.
    src.write_text('''from std import text

const PATH = "папка.1/отчёт.2026.json"
const NAME = match text.rsplit_once(PATH, "/"):
    case Some((_, name)):
        name
    case None:
        PATH
const PARTS = text.rsplit_once(NAME, ".")
assert PARTS == Some(("отчёт.2026", "json"))
assert text.rsplit_once("папка.1/README", "/") == Some(("папка.1", "README"))
const PAIR = b"zababab".find(b"ab", 2)
const QUAD = b"zababab".rfind(b"abab", 6)
assert PAIR == Some(3 as UInt[64])
assert QUAD == Some(1 as UInt[64])
const OFFSET = b"ababa".rfind(b"aba")
assert OFFSET == Some(2 as UInt[64])
const FIRST_IN_RANGE = b"ababa".find(b"aba", 1, 5)
const LAST_IN_RANGE = b"ababa".rfind(b"aba", 0, 4)
assert FIRST_IN_RANGE == Some(2 as UInt[64])
assert LAST_IN_RANGE == Some(0 as UInt[64])
''')
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, binary)
    run(binary)

    # Pipeline stages follow the same dependency and effect checks as nested calls.
    pipes = """from std import text, list, iter
const TAIL = text.rsplit(LOG, "|") |> iter.limit(it, 2) |> list.collect
const LOG = "2026-12-26|запуск|ok|42"
const N = BASE |> plus(amount = OFFSET, value = it) |> (x => x * 2)
const BASE = 20
const OFFSET = 1
function plus(value: Int, amount: Int) -> Int:
    return value + amount
const CURSOR = text.rsplit("a,,b", ",")
const LIST = CURSOR |> list.collect
assert LIST == ["b", "", "a"]
assert TAIL == ["42", "ok"]
assert N == 42
function id[T](x: T) -> T:
    return x
function add(x: Int, extra: Int = 1) -> Int:
    return x + extra
const it = 20
const ANSWER = it |> add(it, extra = 1) |> (it => it * 2) |> id::[Int]
distinct type Id = Int where value <= ANSWER
assert ANSWER == 42
"""
    src.write_text(pipes)
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, binary)
    run(binary)
    src.write_text(pipes.replace("const OFFSET = 1", "const OFFSET = N"))
    run(cli, "check", src, error="E_CONST_CYCLE")
    src.write_text(pipes.replace("return value + amount", 'ignore console.write_line("never")\n    return value + amount'))
    run(cli, "check", src, error="E_EFFECT")
    src.write_text("""function noisy(x: Int) -> Int:
    ignore console.write_line("never")
    return x
const BAD = 1 |> (x => noisy(x))
""")
    message = run(cli, "check", src, error="E_EFFECT")
    assert "constant 'BAD' requires a pure expression but may have effect 'io'" in message, message
    assert "lambda called here" in message and "call to 'noisy'" in message, message
    assert "<lambda:" not in message and "<constant " not in message, message
    for flags in ([], ["--jit"]):
        run(cli, "repl", *flags, stdin="const HALF = 21\nconst N = HALF |> (x => x * 2)\nN\n", output="42\n")

    src.write_text("const N = 1 |> (x => Some(x))?\n")
    message = run(cli, "check", src, error="E_CONST")
    assert "'?' cannot return from a constant initializer" in message and "match" in message, message
    src.write_text("""const MAYBE = 1 |> (x => Some(x))
const VALUE = match MAYBE:
    case Some(n):
        n
    case None:
        0
assert VALUE == 1
""")
    run(cli, "start", src)

    # The value exceeds the old 65536-bit ceiling but fits the live budget.
    src.write_text('from std import numbers\nconst X = numbers.parse_int("' + "9" * 20000 +
                   '")\nassert X == Ok(10 ** 20000 - 1)\n')
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, binary)
    run(binary)
    src.write_text("const HUGE = (1 << 600000) + 1\nconst WIDE = HUGE * HUGE\n")
    message = run(cli, "check", src, error="E_LIMIT")
    assert "wide Int arithmetic" in message and "constant 'WIDE'" in message, message
    src.write_text("const HUGE = 1 << 100000000\n")
    assert "bit budget" in run(cli, "check", src, error="E_LIMIT")
    src.write_text("const N = 1 << -1\n")
    run(cli, "check", src, error="E_SHIFT")
    # A power-of-two factor uses a shift at the same width as the rejected product.
    src.write_text("""const P = 1 << 600000
const FACTOR = P + 1
const SCALED = P * FACTOR
assert SCALED == (FACTOR << 600000)
assert SCALED != 0
""")
    run(cli, "start", src)
