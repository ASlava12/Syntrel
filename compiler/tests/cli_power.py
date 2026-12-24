"""Integer and floating exponents, evaluation order, policies and operator boundaries."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()

def run(*args, stdin="", status=0):
    p = subprocess.run([cli, *args], input=stdin, text=True, capture_output=True, timeout=30)
    assert p.returncode == status, p
    return p

for mode in ([], ["--jit"]):
    session = run("repl", *mode, stdin="val x = 2\nval y = 10\nx ** y\n:quit\n")
    assert session.stdout == "1024\n" and not session.stderr, session

with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "powers.lang"
    source.write_text('''
function cursor(inout i: Int) -> Int:
    i += 1
    return i

@test
function powers():
    assert 2 ** 3 ** 2 == 512
    assert -2 ** 2 == -4
    assert (-2) ** 2 == 4
    assert 0 ** 0 == 1
    assert 2 ** 100 == 1267650600228229401496703205376
    assert 2 ** 3 * 2 == 16
    assert 2.0 ** -3 == 0.125
    assert 1 ** (2 ** 100) == 1
    var i = 0
    var xs = [9, 3]
    xs[cursor(inout i)] **= cursor(inout i)
    assert i == 2
    assert xs == [9, 9]

@test
function policies():
    val wrapped: Wrapping[UInt[8]] = 2 ** 8
    assert wrapped == 0
    val capped: Saturating[Int[8]] = 2 ** 8
    assert capped == 127
    val exp: Int[8] = -128
    assert (-1.0) ** exp == 1.0
    var base: UInt[8] = 255
    base **= 1
    assert base == 255
    base **= match true:
        case true:
            0
        case false:
            1
    assert base == 1
    val single: Int[1] = -1
    assert single ** 3 == single
    val count: UInt[1] = 1
    assert 42 ** count == 42
    assert 2 ** 3 as Float[64] == 8.0
    assert -2 ** 7 as Int[8] == -128
    val negative: Int[8] = -2 ** 2
    assert negative == -4
    var f: Float[32] = 2.0
    f **= -2
    assert f == 0.25
    val x: Int[8] = -2
    assert x ** 7 == -128
    assert x ** 0 == 1

@test
function floating():
    assert 9.0 ** 0.5 == 3.0
    assert 4.0 ** -0.5 == 0.5
    assert 0.0 ** 0.0 == 1.0
    assert (-2.0) ** 3.0 == -8.0
    val invalid = (-4.0) ** 0.5
    assert invalid != invalid
    assert 0.0 ** -0.5 == 1.0 / 0.0
    val half: Float[32] = 0.5
    val root: Float[32] = 9.0 ** half
    assert root == 3.0
    val chain: Float[32] = 2.0 ** 4.0 ** 0.5
    assert chain == 4.0
    var value: Float[32] = 81.0
    value **= 0.5
    assert value == 9.0
    value **= match true:
        case true:
            0.5
        case false:
            1.5
    assert value == 3.0

@test
function oracle():
''' + "".join(f"    assert ({base}) ** {n} == {base ** n}\n"
              for base in (-7, 0, 3) for n in (0, 1, 2, 7, 32, 99)))
    for mode in ("--both", "--aot"):
        p = run("test", mode, source)
        assert "4 passed, 0 failed" in p.stdout and not p.stderr, p

    # Multiplication by one set bit may include the sign bit. Check both
    # operand orders around machine word boundaries against Python integers.
    products = []
    for n in (0, 1, 31, 32, 63, 64, 127, 257):
        for factor in (1 << n, -(1 << n)):
            for value in (0, -1, 3, -(2**67 + 7)):
                for a, b in ((factor, value), (value, factor)):
                    products.append(f"    assert ({a}) * ({b}) == {a*b}\n")
    source.write_text("@test\nfunction products():\n" + "".join(products))
    for mode in ("--both", "--aot"):
        assert "1 passed" in run("test", mode, source).stdout

    source.write_text("""
@test
function negative():
    ignore 2 ** -1
@test
function overflow():
    var x: UInt[8] = 2
    x **= 8
@test
function former_budget():
    assert 2 ** 65536 > 0
    val wide = 2 ** 16777216
    assert (wide >> 16777216) == 1
    val two = 2
    assert two ** 16777216 == wide
    assert ((-wide - 1) >> 16777216) == -2
    assert ((wide * 3) >> 16777216) == 3
@test
function budget():
    ignore 2 ** 4294967296
""")
    for mode in ("--both", "--aot"):
        p = run("test", mode, source, status=1)
        assert "1 passed, 3 failed" in p.stdout, p
        for message in ("negative exponent", "E_OVERFLOW", "E_LIMIT"):
            assert message in p.stderr, p
    for snippet in ("val x: Float[32] = 2.0\nval y: Float[64] = 0.5\nignore x ** y",
                    "var x = 2\nx **= 0.5", "var x = 2.0\nx **= true"):
        source.write_text(snippet + "\n")
        assert "E_TYPE" in run("check", source, status=1).stderr
    for expr, code in (("2 ** 3.5", "E_TYPE"), ("true ** 2", "E_TYPE"),
                       ("1 & -2 ** 3", "E_SYNTAX"), ("2 as UInt[8] ** 3", "E_SYNTAX")):
        source.write_text(f"ignore {expr}\n")
        assert code in run("check", source, status=1).stderr

    # Keep libm power out of executables using only basic Float arithmetic.
    nm = shutil.which("nm")
    for expression, expected in (("9.0 + 0.5", "9.5"), ("9.0 ** 0.5", "3.0")):
        source.write_text(f'val result = {expression}\nconsole.write_line(f"{{result}}")?\n')
        binary = Path(work) / "app"
        run("build", source, binary)
        assert subprocess.check_output([binary], text=True, timeout=10).strip() == expected
        if nm:
            symbols = subprocess.check_output([nm, binary], text=True, timeout=10)
            assert ("new_lang_float_pow" in symbols) == ("**" in expression), expression
