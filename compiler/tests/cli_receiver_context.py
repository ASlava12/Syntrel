"""A result context can fill missing receiver slots across method chains."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "main.lsyn"
    app = src.with_suffix("")
    source = """\
from std import json
function read(raw: Text) -> Result[Int, Text]:
    return json.deserialize(raw).map_error(_ => "bad")
function fallback(raw: Text) -> Int:
    return json.deserialize(raw).map_error(_ => "bad").recover(_ => 17)
function many(raw: Text) -> Result[List[Int], Text]:
    return json.deserialize(raw).map_error(_ => 12).map_error(_ => "bad")
function decode[T](raw: Text) -> Result[T, Text]:
    return json.deserialize(raw).map_error(_ => "bad")
struct Box[T]:
    value: Option[T]
extend[T] Box[T]:
    function get(self: Self) -> Option[T]:
        return self.value
    function choose(self: Self, other: T) -> T:
        return self.value.value_or(other)
    function keep(self: Self) -> Self:
        return self
function empty[T]() -> Box[T]:
    return Box(None)
function value() -> Option[Int]:
    return empty().keep().get()
const C: Option[Int] = empty().get()
assert value() == None
assert C == None
val default_byte: UInt[8] = 17
val chosen = empty().choose(default_byte)
assert chosen == default_byte
val word = empty().keep().get().value_or("missing")
assert word == "missing"
val num = None.value_or(5)
assert num == 5
val negative = None.value_or(-1)
assert negative == -1
val default_fraction = None.value_or(-1.5)
assert default_fraction == -1.5
val recovered = Err("invalid").value_or(0)
assert recovered == 0
val typed: UInt[8] = None.value_or(255)
assert typed == 255
val parsed = "123".parse_int().value_or(default_byte)
assert parsed == 123
assert read("3") == Ok(3)
assert read("true") == Err("bad")
assert fallback("5") == 5
assert fallback("false") == 17
assert many("[1,2]") == Ok([1,2])
assert decode::[Bool]("true") == Ok(true)
val failed: Result[Int, Bool] = Err("oops").map_error(e => e == "oops")
val mapped: Result[Bool, Text] = Ok(4).map(n => n == 4)
assert failed == Err(true)
assert mapped == Ok(true)
function wrap[T](x: T) -> Box[T]:
    return Box(Some(x))
val list: Option[List[Int]] = wrap([]).get()
val byte: Option[UInt[8]] = wrap(200).get()
assert list == Some([])
assert byte == Some(200)
val data: Result[Int, json.ByteBindError] = json.deserialize_bytes("42".encode_utf8())
assert data == Ok(42)
function small(n: Int) -> Result[UInt[8], Text]:
    return n.try_as().map_error(_ => "range")
function decimal(raw: Text) -> Float[32]:
    return raw.parse_float().recover(_ => 0.0)
assert small(255) == Ok(255)
assert small(256) == Err("range")
assert decimal("1.25") == 1.25
assert decimal("bad") == 0.0
val fixed: Result[UInt[8], json.BindError] = json.deserialize("45")
val fraction: Result[Float[32], json.BindError] = json.deserialize("1.25")
assert fixed == Ok(45)
assert fraction == Ok(1.25)
val converted: Result[UInt[8], ConversionError] = 15.try_as()
assert converted == Ok(15)
"""
    src.write_text(source)
    for mode in ("start", "start-jit"):
        subprocess.run([cli, mode, src], check=True, timeout=30)
    subprocess.run([cli, "build", src, app], check=True, timeout=45)
    subprocess.run([app], check=True, timeout=15)

    # Nested owner patterns can supply missing constructor parameters.
    # Check built-in methods, their pipeline forms and a user extension.
    src.write_text("""\
from std import option, result
function forward(x: Option[Result[Int, Text]]) -> Result[Option[Int], Text]:
    return x.transpose()
function back(x: Result[Option[Int], Text]) -> Option[Result[Int, Text]]:
    return x.transpose()
assert forward(None) == Ok(None)
assert forward(Some(Ok(7))) == Ok(Some(7))
assert forward(Some(Err("bad"))) == Err("bad")
assert forward(back(Ok(None))) == Ok(None)
assert forward(back(Ok(Some(7)))) == Ok(Some(7))
assert forward(back(Err("bad"))) == Err("bad")
val start: Option[Result[Int, Text]] = Some(Ok(2))
assert start.transpose() == Ok(Some(2))
assert option.transpose(back(Err("bad"))) == Err("bad")
assert forward(result.transpose(Ok(None))) == Ok(None)
const PRESENT: Result[Option[Int], Text] = Some(Ok(7)).transpose()
const GONE: Result[Option[Int], Text] = None.transpose()
const BROKEN: Result[Option[Int], Text] = Some(Err("oops")).transpose()
assert PRESENT == Ok(Some(7))
assert GONE == Ok(None)
assert BROKEN == Err("oops")
function optional(x: Option[Result[Int, Text]]) -> Result[Int, Text]:
    val n = x.transpose()?
    return Ok(n.value_or_else(() => 4))
assert optional(None) == Ok(4)
assert optional(Some(Ok(7))) == Ok(7)
assert optional(Some(Err("fail"))) == Err("fail")
function pipeline(x: Option[Result[Int, Text]]) -> Result[Option[Int], Text]:
    return x |> option.transpose |> result.transpose |> option.transpose
assert pipeline(None) == Ok(None)
assert pipeline(Some(Ok(11))) == Ok(Some(11))
assert pipeline(Some(Err("bad"))) == Err("bad")
assert None::[Result[Int, Text]].transpose() == Ok(None)
val tagged: Option[Result[Option[Int], Text]] = Some(Ok(None))
assert tagged.transpose() == Ok(Some(None))
val a: Result[Option[Int], Text] = None.transpose()
assert a == Ok(None)
val b: Result[Option[Int], Text] = Some(Ok(2)).transpose()
assert b == Ok(Some(2))
val c: Option[Result[Int, Text]] = Ok(None).transpose()
assert c.transpose() == Ok(None)
val d: Option[Result[Int, Text]] = Err("bad").transpose()
assert d.transpose() == Err("bad")
struct Parcel[T]:
    value: T
extend[A, B] Parcel[Result[A, B]]:
    function opened(self: Self) -> Result[A, B]:
        return self.value
val received: Result[Int, Text] = Parcel(Ok(7)).opened()
assert received == Ok(7)
""")
    for mode in ("start", "start-jit"):
        subprocess.run([cli, mode, src], check=True, timeout=30)
    subprocess.run([cli, "build", src, app], check=True, timeout=45)
    subprocess.run([app], check=True, timeout=15)

    # Resolve a long path without retrying its receiver for each method.
    src.write_text(source.replace("empty().keep().get()", "empty()" + ".keep()" * 128 + ".get()"))
    subprocess.run([cli, "start", src], check=True, timeout=30)

    def rejected(statement, code, message):
        src.write_text("from std import json\n" + statement + "\n")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=15)
        assert p.returncode == 1 and f"error[{code}]" in p.stderr and message in p.stderr, p
        assert "<method:" not in p.stderr and "$0" not in p.stderr and "<pending-error>" not in p.stderr, p

    rejected('ignore json.deserialize("1").map_error(_ => "bad")', "E_INFER", "parameter 'T'")
    rejected('val x: Result[Bool, Text] = json.deserialize::[Int]("3").map_error(_ => "bad")',
             "E_TYPE", "result of 'map_error'")
    rejected('val x: Result[Int, Text] = json.deserialize("3").map_error(_ => true)',
             "E_TYPE", "expected Text, found Bool")
    rejected('val x: Result[Int, Text] = json.deserialize("3").map(_ => 1)',
             "E_INFER", "parameter 'T'")
    rejected('val x: Int = json.deserialize("3").recover(_ => "wrong")',
             "E_TYPE", "expected Int, found Text")
    rejected('ignore 1.try_as()', "E_INFER", "target type")
    rejected('val x: Text = 1.try_as().recover(_ => "")', "E_TYPE", "try_as")
    rejected('val x: Int = "2".parse_float().recover(_ => 0)', "E_TYPE", "parse_float")

    for flags in ([], ["--jit"]):
        commands = """val n: UInt[8] = 15.try_as().recover(_ => 0)
val f: Float[32] = "2.5".parse_float().recover(_ => 0.0)
:type n
:type f
n
:quit
"""
        p = subprocess.run([cli, "repl", *flags], input=commands, capture_output=True, text=True, timeout=20)
        assert not p.returncode and not p.stderr and p.stdout.splitlines() == ["UInt[8]", "Float[32]", "15"], p

    # Keep the caller text unchanged while the method stops exposing T.
    # A previous successful specialization must not hide a missing argument.
    original = """\
struct Box[T]:
    value: Option[T]
extend[T] Box[T]:
    function get(self: Self) -> Option[T]:
        return self.value
function empty[T]() -> Box[T]:
    return Box(None)
function value() -> Option[Int]:
    return empty().get()
"""
    changed = original.replace("Option[T]:\n        return self.value", "Option[Bool]:\n        return None")
    src.write_text(original)
    with subprocess.Popen([cli, "check", "--session", src], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True) as session:
        try:
            for index, (text, prefix) in enumerate(((original, "OK:"), (original, "OK:"),
                                                    (changed, "error[E_INFER]"), (original, "OK:"))):
                if index:
                    src.write_text(text)
                    session.stdin.write("\n")
                    session.stdin.flush()
                line = next((s for s in session.stdout if s.startswith(("OK:", "error["))), "")
                assert line.startswith(prefix), (index, line)
                if index == 1:
                    assert "0 checked" in line, line
                if index == 2:
                    assert "parameter 'T' of empty" in line, line
                    cold = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=15)
                    assert cold.returncode == 1 and line in cold.stderr, cold
        finally:
            session.communicate(":quit\n", timeout=10)

    rejected("ignore Some(1).transpose()", "E_NAME", "has no receiver method 'transpose'")
    rejected("val item: Result[Int, Text] = Ok(7)\nignore item.transpose()",
             "E_NAME", "has no receiver method 'transpose'")
    for init in ("Result[Option[Int], Text] = Ok(None)", "Option[Result[Int, Text]] = None"):
        rejected(f"val item: {init}\nval lost = item.transpose()", "E_MUST_USE", "lost")
