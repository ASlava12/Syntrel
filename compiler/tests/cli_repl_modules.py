"""Edit dependencies while the same REPL process retains user values."""
from pathlib import Path
import subprocess
import sys
import tempfile


def session(root, jit):
    model = root / "pkg" / "model.lsyn"
    model.parent.mkdir()
    api = root / "api.lsyn"
    original = """module pkg.model
## First constant
public const MAGIC = 1
public type Payload = Bytes
public interface Fetch[T]:
    ## First reader
    function fetch(self: Self) -> T
struct Hidden:
    code: Int

extend Hidden:
    function secret(self: Self) -> Int:
        return self.code

public struct Item[T]:
    value: T

extend[T] Item[T]:
    ## First method
    function unwrap(self: Self) -> T:
        return self.value

public struct Card:
    label: Text
    module backing: Text

public function card() -> Card:
    return Card("visible", "hidden")

## First version
public function score(x: Item[Int]) -> Int:
    ensures result == x.value + 1
    return x.value + 1
"""
    model.write_text(original)
    api.write_text("""module api
from pkg.model import Item, score
public function read(x: Item[Int]) -> Int:
    return score(x)
""")
    empty = root / "empty.lsyn"
    empty.write_text("")
    (root / "script.lsyn").write_text('ignore console.write_line("unexpected")\n')
    (root / "extra.lsyn").write_text("module extra\nfrom pkg.model import Item\n")
    args = [sys.argv[1], "repl", *jit]
    if jit:
        args += ["--root", str(root)]
    proc = subprocess.Popen(args, cwd=root.parent if jit else root,
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)

    def send(code, *expected):
        proc.stdin.write(code + "\n")
        proc.stdin.flush()
        for line in expected:
            got = proc.stdout.readline()
            if got != line + "\n":
                raise AssertionError((code, line, got))

    try:
        send("import empty\nimport api\nfrom pkg.model import Item, score\n"
             "val items = [Item(12)]\nval token = Shared(1)\nval alias = token\n"
             "val other = {1: 2}\napi.read(items[0])", "13")
        send(":modules", "api", "empty", "pkg.model", "std.collections")
        send("import pkg.model as model\n:complete :help model.Hidden.\n:complete :help Hidden.\n"
             ":help model.Hidden.secret\n:complete :help model.Item.", "unwrap", "value")
        send("function current() -> Int:\n    return api.read(Item(12))\n\ncurrent()", "13")
        send('from pkg.model import card\n{"x": card()}', '{"x": pkg::model::Card(label = "visible", ...)}')
        send(":help model.MAGIC", "const MAGIC = 1", "First constant")
        send(":help model.Fetch.fetch\n42", "function fetch(self: Self) -> T", "First reader", "42")
        send(":help model.Payload\n:complete :help model.Payload.dec\n42", "type Payload = Bytes", "decode_utf8", "42")
        send(":help score", "function score(x: Item[Int]) -> Int:", "    ensures result == x.value + 1", "First version")
        send(":complete :help Item.un\n:help Item.unwrap", "unwrap",
             "function unwrap(self: Self) -> T:", "First method", "Self = Item[T]")
        # Saved function values keep their original code, including transitive calls.
        send("val previous: (Item[Int]) -> Int effects [] = x => api.read(x)")
        updated = original.replace("First", "Second").replace("+ 1", "+ 2").replace("Payload = Bytes", "Payload = Text")
        model.write_text(updated)
        empty.write_text("invalid !\n")
        # Repeated imports neither reread changed files nor act as :reload.
        send("import empty\nimport api\nfrom pkg.model import Item, score\napi.read(items[0])", "13")
        send("import extra\nfrom std import list\napi.read(items[0])", "13")
        send(":help model.MAGIC", "const MAGIC = 1", "First constant")
        send(":help model.Fetch.fetch\n42", "function fetch(self: Self) -> T", "First reader", "42")
        send(":help model.Payload\n:complete :help model.Payload.dec\n42", "type Payload = Bytes", "decode_utf8", "42")
        send(":help score", "function score(x: Item[Int]) -> Int:", "    ensures result == x.value + 1", "First version")
        send(":complete :help Item.un\n:help Item.unwrap", "unwrap",
             "function unwrap(self: Self) -> T:", "First method", "Self = Item[T]")
        empty.write_text("")
        send(":reload\napi.read(items[0])\ncurrent()\nalias == token\nother", "14", "14", "true", "{1: 2}")
        send(":help model.MAGIC", "const MAGIC = 1", "Second constant")
        send(":help model.Fetch.fetch\n42", "function fetch(self: Self) -> T", "Second reader", "42")
        send(":help model.Payload\n:complete :help model.Payload.enc\n42", "type Payload = Text", "encode_utf8", "42")
        send(":help score", "function score(x: Item[Int]) -> Int:", "    ensures result == x.value + 2", "Second version")
        send(":complete :help Item.un\n:help Item.unwrap", "unwrap",
             "function unwrap(self: Self) -> T:", "Second method", "Self = Item[T]")
        send("previous(items[0])\ncurrent()", "13", "14")
        model.write_text(original.replace("value: T", "value: T\n    other: Int = 0"))
        send(":reload\napi.read(items[0])", "14")
        model.write_text(original.replace("x.value + 1", "unknown_variable"))
        send(":reload\ncurrent()", "14")
        model.unlink()
        send("from std import numbers\n:reload\ncurrent()", "14")
        send(":help model.MAGIC", "const MAGIC = 1", "Second constant")
        send(":help model.Fetch.fetch\n42", "function fetch(self: Self) -> T", "Second reader", "42")
        send(":help model.Payload\n:complete :help model.Payload.enc\n42", "type Payload = Text", "encode_utf8", "42")
        send(":help score", "function score(x: Item[Int]) -> Int:", "    ensures result == x.value + 2", "Second version")
        send(":complete :help Item.un\n:help Item.unwrap", "unwrap",
             "function unwrap(self: Self) -> T:", "Second method", "Self = Item[T]")
        model.write_text(original.replace("+ 1", "+ 5"))
        send(":reload\ncurrent()", "17")
        send("import script\ncurrent()", "17")
        # A failed cell must not pin the sources of a newly imported module.
        fresh = root / "fresh.lsyn"
        fresh.write_text("public function read() -> Int:\n    return 3\n")
        send(':reset\nfrom std import iter\nfrom std import (\n    iter,\n)\nfrom fresh import read\n'
             'assert false, "rollback"\n\niter.nth([42], 0)', "Option[Int].Some(value = 42)")
        fresh.write_text("public function read() -> Int:\n    return 9\n")
        send("from fresh import read\nread()", "9")
        # Empty lists must participate in compatibility checks.
        send("from pkg.model import Item\nval vacant: List[Item[Int]] = []\nvacant.length()", "0")
        model.write_text(original.replace("value: T", "value: T\n    other: Int = 0"))
        send(":reload\nvacant.length()", "0")
        send(":quit")
        out, err = proc.communicate(timeout=10)
        if proc.returncode != 1 or out or err.count("error[") != 7:
            raise AssertionError((proc.returncode, out, err))
        for text in ("E_VISIBILITY", "Hidden", "E_REPL_RELOAD", "binding 'items'", "binding 'vacant'", "unknown_variable",
                     "model.lsyn:", "E_IMPORT", "E_MODULE", "E_ASSERT", "rollback"):
            if text not in err:
                raise AssertionError((text, err))
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


for options in ([], ["--jit"]):
    with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
        session(Path(work), options)

# Generic names are static bindings. Concrete function values retain the
# code version and captured runtime values from their defining cell.
for options in ([], ["--jit"]):
    program = """function identity[T](x: T) -> T:
    return x

function partial[Marker, T](x: T) -> T:
    return x

var n = 5
val f = identity
val g = f
val h = partial::[Text]
:vars
:type f
:type h
:effects f
:help g
n = f(n + 1)
n
f("tea")
h(true)
from std import list, iter
list.collect(iter.map([1, 2], g))
:drop f
g(true)
val add: (Int) -> Int effects [] = x => g(x + n)
:drop g n
add(9)
:vars
:reset
:vars
:quit
"""
    proc = subprocess.run([sys.argv[1], "repl", *options], input=program,
                          capture_output=True, text=True, timeout=15)
    assert proc.returncode == 0 and not proc.stderr, proc
    assert proc.stdout.splitlines() == [
        "var n: Int", "val f: identity[T]", "val g: identity[T]", "val h: partial[Text, T]",
        "identity[T]", "partial[Text, T]", "[]", "function identity[T](x: T) -> T:",
        "6", '"tea"', "true", "[1, 2]", "true", "15",
        "val h: partial[Text, T]", "val add: (Int) -> Int effects []",
    ], proc
    effects = """function noisy[T](x: T) -> T:
    ignore stdout.write_line("seen")
    return x

val record_it = noisy
:effects record_it
:effects record_it(true)
:stats
record_it(3)
"""
    proc = subprocess.run([sys.argv[1], "repl", *options], input=effects,
                          capture_output=True, text=True, timeout=15)
    assert proc.returncode == 0 and not proc.stderr, proc
    lines = proc.stdout.splitlines()
    assert lines[:2] == ["[]", "[io]"] and lines[3:] == ["seen", "3"], proc
    assert "callable_modules" not in lines[2] and "identity_fallbacks=0" in lines[2], proc

    bad = """function identity[T](x: T) -> T:
    return x

val f = identity
val uncommitted = (
    f
)
assert false, "rollback alias"

:vars
val f = 2
f = identity
:drop f missing
f(true)
val g = f
:drop f
g(3)
f(4)
:reset
g(5)
"""
    proc = subprocess.run([sys.argv[1], "repl", *options], input=bad,
                          capture_output=True, text=True, timeout=15)
    assert proc.returncode == 1 and proc.stdout.splitlines() == ["val f: identity[T]", "true", "3"], proc
    assert "error[E_ASSERT]" in proc.stderr and "rollback alias" in proc.stderr, proc
    assert proc.stderr.count("error[E_NAME]") == 4 and "error[E_MUTABILITY]" in proc.stderr, proc
    assert "previous binding: <repl:2>" in proc.stderr, proc

    with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
        source = Path(work) / "lib.lsyn"
        original = "public function label[T](x: T) -> Int:\n    ignore x\n    return 1\n"
        source.write_text(original)
        args = [sys.argv[1], "repl", "--root", work, *options]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True) as proc:
            def check_cell(code, *expected):
                proc.stdin.write(code + "\n98765\n")
                proc.stdin.flush()
                for line in (*expected, "98765"):
                    assert proc.stdout.readline() == line + "\n", (code, line)
            check_cell("import lib\nval a = lib.label\nval b = a\n:drop a\n"
                       "val fixed: (Int) -> Int effects [] = b\nb(true)", "1")
            source.write_text(original.replace("return 1", "return 2").replace("[T](x: T)", "[A](x: A)"))
            check_cell(":reload\n:type b\nb(1)\nfixed(1)", "lib.label[A]", "2", "1")
            for invalid in (original.replace("public ", ""), original.replace("label", "other"),
                            original.replace("[T](x: T)", "(x: Int)")):
                source.write_text(invalid)
                check_cell(":reload\nb(1)\nfixed(1)", "2", "1")
            source.write_text(original.replace("return 1", "return 3"))
            out, err = proc.communicate(":reload\nb(1)\nfixed(1)\n:quit\n", timeout=10)
            assert proc.returncode == 1 and out.splitlines() == ["3", "1"], (out, err)
            assert err.count("error[E_REPL_RELOAD]") == 2 and "error[E_VISIBILITY]" in err, err
            assert "use :drop b" in err, err

    pipeline = """from std import iter, list
function first[A, B](pair: (A, B)) -> A:
    val (key, value) = pair
    ignore value
    return key

val key = first::[Text]
[("чай", 3)] |> iter.map(it, key) |> list.collect(it)
[("кофе", true)] |> iter.map(it, key) |> list.collect(it)
[(42, true)] |> iter.map(it, key) |> list.collect(it)
:type key
[("чай", "горячий")] |> iter.map(it, key) |> list.collect(it)
"""
    proc = subprocess.run([sys.argv[1], "repl", *options], input=pipeline,
                          capture_output=True, text=True, timeout=15)
    assert proc.returncode == 1 and proc.stdout.splitlines() == [
        '["чай"]', '["кофе"]', "first[Text, B]", '["чай"]'
    ], proc
    assert proc.stderr.count("error[") == 1 and "explicit type argument requires Text" in proc.stderr, proc
    assert "tuple item 1 of parameter 'pair' requires Int" in proc.stderr, proc
    assert "binding 'key' fixes 'A' to Text: <repl:3>:1:5" in proc.stderr, proc

    direct = pipeline.split('val key =')[0] + """val key = first::[Text]
key((1, true))
key(("a", 1))
val g = key
:drop key
g((1, false))
g(("b", 2))
val byte_key = first::[UInt[8]]
byte_key((255, true))
byte_key((256, false))
byte_key((0, "ok"))
"""
    proc = subprocess.run([sys.argv[1], "repl", *options], input=direct,
                          capture_output=True, text=True, timeout=15)
    assert proc.returncode == 1 and proc.stdout.splitlines() == ['"a"', '"b"', '255', '0'], proc
    assert proc.stderr.count("error[E_TYPE]") == 2 and proc.stderr.count("error[E_LITERAL]") == 1, proc
    assert "binding 'key' fixes 'A' to Text: <repl:3>:1:5" in proc.stderr, proc
    assert "binding 'g' fixes 'A' to Text: <repl:6>:1:5" in proc.stderr, proc
    assert "here: <repl:8>:1:4" in proc.stderr and "here: <repl:12>:1:11" in proc.stderr, proc

    # A phantom type argument still depends on the retained nominal schema.
    # Dropping just that name allows reload and leaves unrelated values live.
    with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
        source = Path(work) / "lib.lsyn"
        original = """public struct Box:
    x: Int
public function keep[A, T](x: T) -> T:
    return x
"""
        source.write_text(original)
        args = [sys.argv[1], "repl", "--root", work, *options]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True) as proc:
            proc.stdin.write("import lib\nval get = lib.keep::[lib.Box]\nval n = 7\nget(true)\n")
            proc.stdin.flush()
            assert proc.stdout.readline() == "true\n"
            source.write_text(original.replace("x: Int", "x: Text"))
            out, err = proc.communicate(':reload\nget(n)\n:drop get\n:reload\nn\nlib.Box("a")\n', timeout=10)
            assert proc.returncode == 1 and out.splitlines() == ["7", "7", 'lib::Box(x = "a")'], (out, err)
            assert err.count("error[") == 1 and "error[E_REPL_RELOAD]" in err, err
            assert "use :drop get before :reload" in err, err

# No-op reloads keep the last machine code. A changed function must
# invalidate that code even when the exact same command follows.
with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
    root = Path(work)
    mod = root / "calc.lsyn"
    mod.write_text("public function read() -> Int:\n    return 3\n")
    args = [sys.argv[1], "repl", "--root", str(root), "--jit"]
    with subprocess.Popen(args, cwd=root.parent, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as proc:
        proc.stdin.write("import calc\ncalc.read()\n:reload\ncalc.read()\n:stats\n")
        proc.stdin.flush()
        assert proc.stdout.readline() == "3\n"
        assert proc.stdout.readline() == "3\n"
        assert " hits=1 " in proc.stdout.readline()
        mod.write_text("public function read() -> Int:\n    return 8\n")
        out, err = proc.communicate(":reload\ncalc.read()\n:stats\n:quit\n", timeout=10)
        if proc.returncode or err or not out.startswith("8\n") or " hits=1 " not in out:
            raise AssertionError((out, err))
    invalid = subprocess.run([sys.argv[1], "repl", "--root", str(mod)],
                             input="", capture_output=True, text=True, timeout=10)
    if invalid.returncode != 1 or "E_IMPORT" not in invalid.stderr:
        raise AssertionError(invalid)

# Distinct implementations occupy the same byte offsets. Each frame must
# report the version that ran, even through a saved function after reload.
for options in ([], ["--jit"]):
    with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
        source = Path(work) / "calc.lsyn"
        source.write_text("public function div(x: Int) -> Int:\n    return 17 // x\n")
        args = [sys.argv[1], "repl", "--trace", "--root", work, *options]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True) as proc:
            proc.stdin.write("import calc\nval old: (Int) -> Int effects [] = x => calc.div(x)\nold(1)\n")
            proc.stdin.flush()
            assert proc.stdout.readline() == "17\n"
            source.write_text("public function div(x: Int) -> Int:\n    return 99 // x\n")
            out, err = proc.communicate(":reload\nold(0)\ncalc.div(0)\n", timeout=10)
            parts = err.split("error[E_DIVIDE_ZERO]")
            if (proc.returncode != 1 or out or len(parts) != 3 or parts[0]
                    or "calc.lsyn [<repl:2>]:2:15" not in parts[1]
                    or "return 17 // x" not in parts[1] or "return 99 // x" in parts[1]
                    or "called from: <repl:5>:1:1" not in parts[1]
                    or "calc.lsyn:2:15" not in parts[2] or "return 99 // x" not in parts[2]):
                raise AssertionError((out, err))

# More than 16 MiB of distinct assignments over time must fit when only the
# last definition is live. Check the original source after repeated slot reuse.
with tempfile.TemporaryFile(mode="w+") as commands:
    commands.write("var f: (Int) -> Int effects [] = x => x\n")
    for i in range(300):
        commands.write(f"f = x => {i} // x # " + "a" * 60000 + "\n")
    commands.write(":stats\nf(1)\nf(0)\n:reset\n:stats\n")
    commands.seek(0)
    proc = subprocess.run([sys.argv[1], "repl"], stdin=commands, capture_output=True,
                          text=True, timeout=15)
    assert proc.returncode == 1 and proc.stderr.count("error[") == 1
    assert "E_DIVIDE_ZERO" in proc.stderr and "<repl:301>:1:14" in proc.stderr
    assert "f = x => 299 // x" in proc.stderr
    assert "callable_modules=1\n299\n" in proc.stdout and proc.stdout.count("callable_modules=") == 1

# Every suggested method on the core generic types must have a help page.
# Specializations are grouped separately in the type overview.
for options in ([], ["--jit"]):
    def query(text):
        result = subprocess.run([sys.argv[1], "repl", *options], input=text, text=True,
                                capture_output=True, timeout=10)
        assert result.returncode == 0 and not result.stderr, result
        return result.stdout.splitlines()

    for owner, nested in (("Option", "Option[Result[T, E]]"), ("Result", "Result[Option[T], E]")):
        overview = query(f":help {owner}\n")
        assert overview[overview.index(nested) + 1] == "  transpose", overview
        names = query(f":complete :help {owner}.\n")
        assert names == sorted(line.strip().split("(")[0] for line in overview if line.startswith("  ")), names
        pages = query("".join(f":help {owner}.{name}\n" for name in names))
        signatures = [line.split()[1].split("(")[0].split("[")[0]
                      for line in pages if line.startswith("function ")]
        assert signatures == [name for name in names if name[0].islower()], pages
        constructors = [line.strip() for line in overview if line.startswith("  ") and line[2].isupper()]
        assert sorted(constructors) == sorted(line for line in pages if line in constructors), pages

    # Built-in enum variants and product fields must each have a working help page.
    for owner in ("FileError", "ProcessStatus", "ConsoleError", "ProcessError", "ProcessPipelineError",
                  "ProcessOutput", "ProcessPipelineOutput", "ConversionError", "ConstructionError",
                  "EncodingError", "SequenceError", "IntegerParseError", "FloatParseError"):
        overview = query(f":help {owner}\n")
        members = [line.strip() for line in overview[1:]]
        names = query(f":complete :help {owner}.\n")
        assert names and names == sorted(line.split("(")[0].split(":")[0] for line in members), overview
        pages = query("".join(f":help {owner}.{name}\n" for name in names))
        assert sorted(pages) == sorted(members), pages

    # The generic index must agree with concrete receivers, including methods
    # that exist only on byte arrays or fixed-width integers.
    for owner, expressions in (
            ("Range", ["range(3)"]), ("Enumerated", ["enumerate([1])"]),
            ("SequenceCursor", ["[1].iter()"]), ("NumberedCursor", ["enumerate([1]).iter()"]),
            ("List", ["[1]"]), ("Shared", ["Shared(1)"]), ("Text", ['"abc"']),
            ("Char", ['"abc"[0]']), ("Bytes", ['b"abc"']), ("Float", ["(1.0)"]),
            ("Array", ["array.fill(1, 2)", "array.fill(1 as UInt[8], 2)"]),
            ("Int", ["(1)", "(1 as Int[8])"]), ("UInt", ["(1 as UInt[8])"])):
        overview = query(f":help {owner}\n")
        names = query(f":complete :help {owner}.\n")
        assert names and names == sorted(line.strip() for line in overview if line.startswith("  ")), overview
        concrete = query("".join(f":help {expr}\n" for expr in expressions))
        assert names == sorted({line.strip() for line in concrete if line.startswith("  ")}), concrete
        pages = query("".join(f":help {owner}.{name}\n" for name in names))
        assert not any("(builtin)" in line for line in pages), pages
        for name in names:
            assert any(f".{name}(" in line or f".{name}::" in line for line in pages), (owner, name, pages)


# Qualified and directly imported names must preserve the module's visibility.
with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
    (Path(work) / "net.lsyn").write_text("""module net
## Public port
public distinct type Port = UInt[16] where (
    value > 0 and
    value < 1024
)
public type Byte = UInt[8]
type Hidden = Text
""")
    for options in ([], ["--jit"]):
        result = subprocess.run([sys.argv[1], "repl", "--root", work, *options], input="""import net
from net import Port as Service, Byte as Octet
:complete :help net.
:complete :help Serv
:help Service
:help net.Port.try_create
:help Service.try_create
:help Octet.to_le_bytes
:help net.Byte
:help net.Hidden
""", text=True, capture_output=True, timeout=10)
        assert result.returncode == 1 and result.stderr.count("error[") == 1, result
        assert "error[E_VISIBILITY]" in result.stderr, result
        assert result.stdout == """Byte
Port
Service
distinct type Port = UInt[16] where (
    value > 0 and
    value < 1024
)
Public port
net.Port.try_create(value: UInt[16]) -> Result[net.Port, ConstructionError]
Returns Err(ConstructionError.ConstraintViolation) if the constraint fails.
Service.try_create(value: UInt[16]) -> Result[Service, ConstructionError]
Returns Err(ConstructionError.ConstraintViolation) if the constraint fails.
UInt[8].to_le_bytes() -> Bytes
type Byte = UInt[8]
""", result

# A renamed generic parent is resolved in the declaring module, even when
# the child itself is imported through a second alias.
with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
    (Path(work) / "model.lsyn").write_text("""module model
interface Hidden:
    function secret(self: Self) -> Int
public interface Source[T]:
    ## Fetch one value.
    function get(inout self: Self) -> Option[T]
""")
    (Path(work) / "api.lsyn").write_text("""module api
from model import Source as InputSource
## A page of results.
public interface Pages[T] extends InputSource[List[T]]:
    function remaining(self: Self) -> UInt[64]
""")
    for options in ([], ["--jit"]):
        result = subprocess.run([sys.argv[1], "repl", "--root", work, *options], input="""import api
import model
from api import Pages as Feed
:complete :help Feed.
:complete :help model.Hidden.
:complete :help Hidden.
:help api.Pages
:help Feed.get
:help Feed.gte
:help model.Hidden.secret
""", text=True, capture_output=True, timeout=10)
        assert result.returncode == 1 and result.stderr.count("error[") == 2, result
        assert "Did you mean 'get'?" in result.stderr and "error[E_VISIBILITY]" in result.stderr, result
        assert result.stdout == """get
remaining
interface api.Pages[T]:
  function get(inout self: Self) -> Option[List[T]]
  function remaining(self: Self) -> UInt[64]
A page of results.
function get(inout self: Self) -> Option[List[T]]
Fetch one value.
""", result

with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
    (Path(work) / "mod.lsyn").write_text("""module mod
## Contact card.
public struct Card:
    ## Public label.
    label: Text
    ## Invisible note.
    module backing: Text

public type Contact = Card
public function card() -> Card:
    return Card("visible", "hidden")
""")
    for options in ([], ["--jit"]):
        result = subprocess.run([sys.argv[1], "repl", "--root", work, *options], input="""import mod
val c = mod.card()
:complete :help mod.Card.
:complete :help mod.Contact.
:help mod.Card
:help mod.Card.label
:help mod.Contact.label
:help c.label
:help mod.Card.backing
:help mod.Contact.backin
:help c.backing
:help mod.Card.labl
""", text=True, capture_output=True, timeout=10)
        assert result.returncode == 1 and result.stderr.count("error[E_NAME]") == 4, result
        assert result.stderr.count("Did you mean") == 1 and "Did you mean 'label'?" in result.stderr, result
        assert result.stdout == """label
label
struct mod.Card:
  label: Text
Contact card.
label: Text
Public label.
label: Text
Public label.
label: Text
Public label.
""", result
