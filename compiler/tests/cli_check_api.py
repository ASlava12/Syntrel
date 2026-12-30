"""Public contract comparison uses separately loaded, verified module graphs."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
with tempfile.TemporaryDirectory() as work:
    old, new = (Path(work) / side / "sensor.lsyn" for side in ("old", "new"))
    for path in (old, new):
        path.parent.mkdir()

    def compare(base, candidate, status, *messages):
        old.write_text(base)
        new.write_text(candidate)
        result = subprocess.run([cli, "check-api", old, new], capture_output=True, text=True, timeout=10)
        assert result.returncode == status, result
        output = result.stderr if status == 1 else result.stdout
        assert not (result.stdout if status == 1 else result.stderr), result
        assert all(message in output for message in messages), result
        assert "<pending-error>" not in output and "<errors>" not in output, result
        return output

    # Locations of calls inside defaults are diagnostic metadata.
    calls = """module sensor
function initial(n: Int) -> Int:
    return n

public struct Limit:
    value: Int = initial(3)

public function read(n: Int = initial(4)) -> Int:
    return n
"""
    callback_api = """module sensor
function lookup(n: Int) -> Int:
    return n
public function read(n: Int) -> Int:
    val handlers = Array(lookup, lookup)
    return handlers[0](n)
"""
    compare(callback_api, callback_api.replace("return n", "return Shared(n).get()"),
            3, "BREAK sensor::read", "effects widened from [] to [identity]")
    shifted = calls.replace("module sensor", "module sensor\n# moved")
    compare(calls, shifted, 0)
    compare(calls, shifted.replace("initial(3)", "initial(5)"), 4, "changed field defaults")
    compare(calls, shifted.replace("initial(4)", "initial(6)"), 4, "changed parameter defaults")

    constant = "module sensor\npublic const SAMPLE = 42\n"
    compare(constant, constant.replace("42", "6 * 7"), 0)
    computed = constant.replace("42", "answer()") + "function answer() -> Int:\n    return 42\n"
    compare(constant, computed, 0)
    compare(computed, computed.replace("42", "43"), 4, "REVIEW sensor::SAMPLE  changed constant value")
    compare(constant, constant.replace("42", "43"), 4, "REVIEW sensor::SAMPLE  changed constant value")
    compare(constant, constant.replace("42", '"42"'), 3, "BREAK sensor::SAMPLE  type changed from Int to Text")
    compare(constant, constant.replace("public ", ""), 3, "removed public constant")

    method = """module sensor
struct Scale:
    value: Int
extend Scale:
    function doubled(self: Self) -> Int:
        return self.value * 2
public const SAMPLE = Scale(21).doubled()
"""
    compare(constant, method, 0)
    compare(method, method.replace("* 2", "* 3"), 4, "REVIEW sensor::SAMPLE  changed constant value")

    choice = """module sensor
public const SAMPLE: Option[Int] = Some(42)
"""
    compare(choice, choice.replace("Some(42)", "Option.Some(6 * 7)"), 0)
    for value in ("Some(43)", "None"):
        compare(choice, choice.replace("Some(42)", value), 4, "REVIEW sensor::SAMPLE  changed constant value")
    derived = """module sensor
const CHOICE: Option[Int] = Some(42)
public const SAMPLE = match CHOICE:
    case Some(n):
        n
    case None:
        0
"""
    compare(constant, derived, 0)
    compare(derived, derived.replace("Some(42)", "None"), 4, "REVIEW sensor::SAMPLE  changed constant value")

    product = """module sensor
public struct Sample:
    name: Text
    data: List[Int]
public const SAMPLE = Sample("猫", [1, 2])
"""
    compare(product, product.replace("1, 2", "1, 1 + 1"), 0)
    compare(product, product.replace("1, 2", "1, 3"), 4, "REVIEW sensor::SAMPLE  changed constant value")
    compare(product, product.replace("public struct", "struct"), 1, "E_VISIBILITY")

    opaque = """module sensor
struct Entry:
    value: Int
public struct Counter:
    module entries: List[Entry] = []
    step: Int = 1
"""
    compare(opaque, opaque, 0)
    report = compare(opaque, opaque.replace("Entry", "Node"), 4, "changed module-only field representation")
    assert "Entry" not in report and "Node" not in report, report
    compare(opaque, opaque.replace("step:", "module step:"), 3, "field step became module-only")
    compare(opaque, opaque.replace("module entries:", "entries:"), 1, "E_VISIBILITY")

    base = '''module sensor
public struct Meter:
    count: Int
public interface Reader:
    function read(self: Self) -> Result[Int, Text]
impl Reader for Meter:
    function read(self: Self) -> Result[Int]:
        return Ok(self.count)
public function measure(value: Int) -> Result[Int]:
    requires value >= 0
    if value == 0:
        return Err("zero")
    return Ok(value)
public function scale(value: Int) -> Int:
    return value
'''
    compare(base, "\n\n"+base.replace('"zero"', '"empty"'), 0, "OK: checked 4 public declarations")
    compare(base, base.replace('"zero"', 'false').replace("return value", "return Shared(value).get()"),
            3, "BREAK sensor::measure", "Result[Int, Text] to Result[Int, Bool]", "effects widened from [] to [identity]")
    compare(base, base.replace("value >= 0", "value > 0"), 4, "REVIEW sensor::measure", "requires or ensures")
    compare(base, base.replace("public function scale", "function scale"), 3, "removed public function")
    compare(base, base.replace("scale(value: Int)", "scale(n: Int)").replace("return value", "return n"),
            3, "changed parameter names")
    compare(base, base.replace("return value", "return unknown"), 1, str(new), "E_NAME")
    compare(base.replace("return value", "return unknown"), base, 1, str(old), "E_NAME")
    compare(base, base.replace("module sensor", "module different"), 3, "module changed")
    compare("module sensor\n", base, 1, "E_API")
    compare(base, base+"public function extra() -> Int:\n    return 7\n", 0, "ADD sensor::extra")
    bounded = base.replace("    return value", "    effects [identity]\n    return value")
    compare(bounded, base, 0, "NARROW sensor::scale")
    compare(base, base.replace('return Ok(value)', 'return Err(17)'), 3, "Text", "Int | Text")
    interface = '''module sensor
public interface Readable[T]:
    function read(self: Self) -> T
'''
    compare(interface, interface+"    function valid(self: Self) -> Bool\n", 3, "added interface requirement")
    compare(interface, interface.replace(" -> T", " -> Bool"), 3, "Readable.read", "result changed")
    data = '''module sensor
public type Label = Text
public struct Counter:
    var n: Int = 0
extend Counter:
    function test(borrow self: Self) -> Result[Int]:
        if self.n == 0:
            return Err("zero")
        return Ok(self.n)
public enum Alarm:
    Low
    High(code: Int)
'''
    compare(data, data.replace("var n", "n").replace("Label = Text", "Label = Bool")
            .replace("High(code: Int)", "High(code: Bool)").replace('"zero"', '42'), 3,
            "field n changed mutability", "variant High", "Counter.test", "type changed from Text to Bool")
    compare(data, data.replace(" = 0\n", "\n"), 3, "removed default for field n")
    compare(data, data.replace(" = 0\n", " = 1\n"), 4, "changed field defaults")
    generic = '''module sensor
public function attempt[T](reason: T) -> Result[Int]:
    return Err(reason)
'''
    compare(generic, generic, 4, "depend on specialization")
    explicit = generic.replace("Result[Int]:", "Result[Int, T]:\n    effects []")
    compare(explicit, explicit, 0, "OK: checked 1")
    imported = '''module sensor
from source import read
public function wrap() -> Result[Int]:
    return read()
'''
    library = '''module source
public function read() -> Result[Int]:
    return Err("offline")
'''
    (old.parent / "source.lsyn").write_text(library)
    (new.parent / "source.lsyn").write_text(library.replace('"offline"', 'false'))
    compare(imported, imported, 3, "sensor::wrap", "Result[Int, Text] to Result[Int, Bool]")
    # A wider private implementation has no impact if it stays unreachable.
    compare(base, base+"function hidden() -> Int:\n    return Shared(1).get()\n", 0, "OK:")
    # Both versions accept the same declared effect bound, even though
    # their bodies use different subsets.
    compare(bounded, bounded.replace("return value", "return Shared(value).get()"), 0, "OK:")
    optional = "module sensor\npublic function scale(x: Int, by: Int = 2) -> Int:\n    return x * by\n"
    compare(optional, optional.replace(" = 2", ""), 3, "removed default for parameter by")
    compare(optional, optional.replace(" = 2", " = 3"), 4, "changed parameter defaults")
    compare(optional, "\n"+optional, 0, "OK:")
    compare(data, "\n"+data, 0, "OK:")
    compare(data, data.replace("High(code: Int)", "High(value: Int)"), 3, "variant High changed parameter names")
    compare(data, data.replace("    Low\n", "    Low\n    Medium\n"), 3, "changed enum variants")
    compare(data, data.replace("borrow self", "self"), 3, "changed parameter passing modes")
    compare(data, data.replace("    function test", "    function probe"), 3, "removed public method")
    compare(base, base.replace("impl Reader for Meter:", "extend Meter:").replace(
        "read(self: Self) -> Result[Int]:", "read(self: Self) -> Result[Int, Text]:"),
        3, "removed public implementation")

    client = Path(work) / "app" / "client.lsyn"
    client.parent.mkdir()
    # A same-named local file should never replace the version being tested.
    (client.parent / "sensor.lsyn").write_text("intentionally invalid\n")

    def with_client(left, right, source, status, *messages):
        old.write_text(left)
        new.write_text(right)
        client.write_text(source)
        result = subprocess.run([cli, "check-api", old, new, "--client", client],
                                capture_output=True, text=True, timeout=10)
        output = result.stdout + result.stderr
        assert result.returncode == status and all(m in output for m in messages), result
        assert "<pending-error>" not in output and "E_INTERNAL" not in output, result
        return output

    # Hidden storage changes may shift raw slots while preserving named calls.
    counter = """module sensor
public struct Counter:
    step: Int = 1
"""
    suffix = "    module cache: Int = 0\n"
    stored = counter + suffix
    renamed = stored.replace("cache", "memo")
    positional = "from sensor import Counter\nassert Counter(2).step == 2\n"
    named = "from sensor import Counter\nassert Counter(step = 2).step == 2\n"
    for left, right in [(stored, renamed), (stored, counter),
                        (stored, stored + "    module extra: Bool = false\n")]:
        report = with_client(left, right, positional, 4, "CLIENT checked", "changed module-only field layout")
        assert "BREAK" not in report and "cache" not in report and "memo" not in report, report
    leading = counter.replace("    step:", suffix + "    step:")
    # Even defaulted fields change closed patterns. An external pattern
    # already requires a wildcard if the old struct has any hidden field.
    closed = """from sensor import Counter
function read(c: Counter) -> Int:
    return match c:
        case Counter(step = x):
            x
"""
    opened = closed.replace("step = x", "step = x, *_")
    extra = "    extra: Int = 0\n"
    for extended in (stored, counter + extra):
        compare(counter, extended, 3, "invalidate closed patterns")
        with_client(counter, extended, positional, 3, "CLIENT checked", "invalidate closed patterns")
        with_client(counter, extended, closed, 3, "BREAK candidate rejected", "E_PATTERN")
        with_client(counter, extended, opened, 3, "CLIENT checked", "invalidate closed patterns")
    report = with_client(stored, stored + extra, opened, 4, "CLIENT checked", "ADD sensor::Counter  field extra")
    assert "module-only field layout" not in report, report
    compare(stored, stored + "    extra: Int\n", 3, "field extra requires an argument")
    with_client(stored, stored + "    extra: Int\n", positional, 3, "BREAK candidate rejected")
    compare(stored, stored + extra.replace("extra", "level") + "    step2: Bool\n", 3, "field step2 requires an argument")
    # Required private state blocks constructors, not positional matching.
    factory_only = stored.replace("cache: Int = 0", "cache: Int")
    shifted = leading.replace("cache: Int = 0", "cache: Int")
    compare(factory_only, shifted, 3, "shorter positional pattern prefix")
    report = with_client(factory_only, shifted, opened.replace("step = x", "x"), 3,
                         "BREAK candidate rejected", "E_VISIBILITY", "positional pattern 1")
    assert "cache" not in report, report
    with_client(factory_only, shifted, opened, 3, "CLIENT checked", "shorter positional pattern prefix")
    old_scale = "module sensor\npublic function scale(x: Int) -> Int:\n    return x\n"
    new_scale = old_scale.replace("x: Int", "x: Int, by: Int = 1")
    with_client(old_scale, new_scale, "from sensor import scale\nassert scale(2) == 2\n",
                3, "CLIENT checked", "affects function values even with defaults")
    with_client(old_scale, new_scale, "from sensor import scale\nval f: (Int) -> Int effects [] = scale\n",
                3, "CLIENT checked", "affects function values even with defaults")
    # Without a contextual arity, the reference retains the full signature.
    with_client(old_scale.replace("    return", "    effects []\n    return"),
                new_scale.replace("    return", "    effects []\n    return"),
                "from sensor import scale\nval f = scale\nassert f(2) == 2\n",
                3, "BREAK candidate rejected", "E_ARGUMENT", "affects function values even with defaults")
    compare(stored, leading, 3, "shorter positional constructor prefix")
    with_client(stored, leading, positional, 3, "BREAK candidate rejected", "E_VISIBILITY")
    with_client(leading, stored, named, 4, "CLIENT checked")
    with_client(leading, leading.replace("cache", "memo"), named, 4, "CLIENT checked")
    required = stored.replace("cache: Int = 0", "cache: Int")
    with_client(stored, required, named, 3, "BREAK candidate rejected", "E_ARGUMENT")
    compare(counter, required, 3, "required module-only field prevents direct construction")
    compare(required, required.replace("cache", "memo"), 4, "changed module-only field layout")
    compare(required, stored, 4, "changed field defaults")
    compare(stored, required.replace("module cache", "cache"), 3, "newly visible field cache requires an argument")
    compare(stored, stored.replace("module cache", "cache"), 4, "changed module-only field layout")
    with_client(stored, leading.replace("module cache", "cache"), positional, 3,
                "CLIENT checked", "positional argument 1 targets a different field")
    # Once the first hidden slot is reached, later fields are named only.
    two = stored + "    limit: Int = 10\n"
    moved = counter + "    limit: Int = 10\n" + suffix
    with_client(moved, two, "from sensor import Counter\nval c = Counter(2, 3)\n", 3, "BREAK candidate rejected")
    with_client(two, moved, "from sensor import Counter\nval c = Counter(2, limit = 3)\n", 4, "CLIENT checked")
    # A moved hidden field must not mask a changed public field contract.
    compare(leading, stored.replace("step: Int = 1", "step: Bool = true"), 3, "field step changed from Int to Bool")
    compare(leading.replace("step:", "var step:"), stored, 3, "field step changed mutability")
    compare(leading, stored.replace("step: Int = 1", "step: Int"), 3, "removed default for field step")
    compare(leading, stored.replace("step:", "stride:"), 3, "changed struct fields or their order")

    uses = '''from sensor import attempt
ignore attempt(42)
ignore attempt("failure")
ignore attempt(43)
assert false
'''
    # Neither client code nor library initializers may execute during checking.
    with_client(generic, generic, uses, 0, "CLIENT checked 2 baseline specializations", "OK:")
    changed = generic.replace("Err(reason)", "Err(false)")
    with_client(generic, changed, uses, 3, "BREAK sensor::attempt::[Int]", "BREAK sensor::attempt::[Text]")
    typed = '''from sensor import attempt
val result: Result[Int, Text] = attempt("offline")
ignore result
'''
    with_client(generic, changed, typed, 3, "BREAK candidate rejected", "E_TYPE", str(client))
    with_client(changed, generic, typed, 1, "E_TYPE", str(client))
    with_client(generic, generic, "pass\n", 1, "E_API", "does not import")
    with_client(generic, generic, "import sensor\npass\n", 4, "depend on specialization")
    with_client(generic, generic+"public function other[T](x: T) -> T:\n    return x\n", uses, 0, "ADD sensor::other")
    with_client(generic, generic.replace("return Err(reason)", "ignore Shared(1).get()\n    return Err(reason)"),
                uses, 3, "effects widened from [] to [identity]")
    with_client(generic, generic.replace("Err(reason)", "Err(missing)"), uses,
                3, "E_NAME", str(new), "instantiation")
    method = '''module sensor
public struct Meter[T]:
    value: T
extend[T] Meter[T]:
    function read(self: Self) -> Result[Int]:
        return Err(self.value)
'''
    calls = "from sensor import Meter\nignore Meter(42).read()\nignore Meter(false).read()\n"
    with_client(method, method.replace("Err(self.value)", 'Err("zero")'), calls,
                3, "Meter", "read::[Bool]", "read::[Int]")
    # Reach a template through a helper in the client graph. The library's
    # dependency named source must come from the corresponding library graph.
    (client.parent / "helper.lsyn").write_text('''module helper
from sensor import attempt
public function probe():
    ignore attempt(42)
''')
    source = "from helper import probe\nprobe()\n"
    transitive = generic.replace("module sensor", "module sensor\nfrom source import read").replace(
        "return Err(reason)", "return read()")
    with_client(transitive, transitive, source, 3, "sensor::attempt::[Int]", "Text] to Result[Int, Bool]")
    # A secondary module name owned by both graphs must not silently shadow.
    (client.parent / "source.lsyn").write_text(library.replace("offline", "different"))
    with_client(transitive, transitive, "import source\n"+uses, 1, "E_API_CONFLICT", "ambiguous")
    # The caller may obtain the specialization through a function value.
    reference = '''from sensor import attempt
val callback: (Text) -> Result[Int, Text] effects [] = attempt
ignore callback("failed")
'''
    with_client(generic, generic, reference, 0, "CLIENT checked 1 baseline specialization")
    with_client(generic, changed, reference, 3, "BREAK candidate rejected", "E_TYPE")
    # Calls within the library are not client coverage.
    internal = generic+'''public function internal():
    ignore attempt(42)
'''
    with_client(internal, internal, "from sensor import internal\ninternal()\n",
                4, "CLIENT checked 0", "depend on specialization")
    # Module identity can differ from either file name.
    nested = generic.replace("module sensor", "module instruments.sensor")
    with_client(nested, nested, uses.replace("from sensor", "from instruments.sensor"),
                0, "CLIENT checked 2", "instruments.sensor")
    # Deleting an imported declaration must identify the client's import.
    with_client(base, base.replace("public function scale", "function scale"),
                "from sensor import scale\nignore scale(4)\n", 3, "E_VISIBILITY", str(client))

    # Equal copies of a shared dependency are accepted independent of order.
    # A mismatch further down a shared branch must still be detected.
    shared = "module source\nfrom detail import reason\npublic function read() -> Result[Int]:\n    return Err(reason())\n"
    detail = 'module detail\npublic function reason() -> Text:\n    return "lost"\n'
    for folder in (old.parent, new.parent, client.parent):
        (folder / "source.lsyn").write_text(shared)
        (folder / "detail.lsyn").write_text(detail)
    for imports in ("import source\nimport sensor\n", "import sensor\nimport source\n"):
        with_client(transitive, transitive, imports+"ignore sensor.attempt(1)\n", 0, "OK:")
    (client.parent / "bridge.lsyn").write_text("module bridge\nimport source\n")
    indirect = "from sensor import attempt\nimport bridge\nignore attempt(1)\n"
    with_client(transitive, transitive, indirect, 0, "OK:")
    (new.parent / "detail.lsyn").write_text(detail.replace("lost", "changed"))
    with_client(transitive, transitive, indirect, 1, "E_API_CONFLICT", "ambiguous", "detail",
                str(client.parent / "detail.lsyn"), str(new.parent / "detail.lsyn"))
    (client.parent / "detail.lsyn").write_text(detail.replace("lost", "local"))
    with_client(transitive, transitive, indirect, 1, "E_API_CONFLICT", "ambiguous", "detail")

    def group(left, right, sources, status):
        old.write_text(left)
        new.write_text(right)
        command = [cli, "check-api", old, new]
        for i, body in enumerate(sources):
            file = Path(work) / f"consumer{i}" / "main.lsyn"
            file.parent.mkdir(exist_ok=True)
            file.write_text(body)
            command.extend(["--client", file])
        result = subprocess.run(command, capture_output=True, text=True, timeout=15)
        assert result.returncode == status, result
        assert result.stdout.count("CLIENT file ") == len(sources), result
        assert result.stdout.count("OK: checked") == int(status == 0), result
        return result.stdout + result.stderr

    pair = generic + "public function echo[T](value: T) -> T:\n    return value\n"
    echo = "from sensor import echo\nassert echo(42) == 42\n"
    group(pair, pair, [typed, uses], 4)
    for sources in ([typed, echo], [echo, typed]):
        report = group(pair, pair, sources, 0)
        assert "REVIEW" not in report, report
    report = group(generic, changed, [typed, uses], 3)
    assert "candidate rejected" in report and "BREAK sensor::attempt::[Int]" in report, report
    report = group(generic, changed, ["pass\n", typed, uses], 1)
    assert "E_API" in report and "E_TYPE" in report and "BREAK sensor::attempt::[Text]" in report, report
    # Same nominal names in separate applications need independent comparisons.
    local = "from sensor import attempt\nstruct Local:\n    field: Int\nignore attempt(Local(3))\n"
    other = local.replace("Int", "Text").replace("Local(3)", 'Local("three")')
    report = group(generic, generic, [local, other], 0)
    assert report.count("CLIENT checked 1 baseline") == 2, report
    report = group(generic, changed, [local, other], 3)
    assert report.count("BREAK sensor::attempt::[main::Local]") == 2, report
    malformed = subprocess.run([cli, "check-api", old, new, "--client", client, "--client"],
                               capture_output=True, text=True, timeout=10)
    assert malformed.returncode == 2, malformed

    def components(before, after, names, status, *messages):
        old.write_text(before)
        new.write_text(after)
        options = [flag for name in names for flag in ("--component", name)]
        result = subprocess.run([cli, "check-api", old, new, *options],
                                capture_output=True, text=True, timeout=15)
        assert result.returncode == status, result
        output = result.stdout + result.stderr
        assert all(m in output for m in messages) and "E_INTERNAL" not in output, result
        return output

    # A packed component uses positional parameters and exact published
    # effects. Source compatibility uses names and permits narrower effects.
    renamed = base.replace("scale(value: Int)", "scale(n: Int)").replace("return value", "return n")
    components(base, renamed, ["scale", "measure"], 0, "OK: checked 2 component v1 contracts")
    components(bounded, base, ["scale"], 3, "published effects changed from [identity] to []")
    components(base, base.replace("scale(value", "scale(borrow value"), ["scale"], 3, "passing mode changed")
    components(base, base.replace('"zero"', "false"), ["measure"], 3,
               "result changed from Result[Int, Text] to Result[Int, Bool]")
    components(base, base.replace("scale(", "other("), ["scale"], 3, "unknown function")
    components(base, base, ["missing"], 1, "E_FUNCTION")
    components(base, base.replace("return value", "return missing"), ["scale"], 1, "E_NAME", str(new))
    opaque = "function f(value: Shared[Int]) -> Int:\n    return value.get()\n"
    plain = "function f(value: Int) -> Int:\n    return value\n"
    components(plain, opaque, ["f"], 3, "Shared identity")
    components(opaque, plain, ["f"], 1, "E_ABI", str(old))
    components(plain, plain, ["f"], 0, "OK:")
    components(base, base.replace("module sensor", "module moved"), ["scale"], 3, "entry name changed")
    mixed = subprocess.run([cli, "check-api", old, new, "--component", "scale", "--client", client],
                           capture_output=True, text=True, timeout=10)
    assert mixed.returncode == 2, mixed

    schema = """module sensor
@derive(Deserialize)
public struct Reading:
    @wire_name("raw")
    value: Int
"""
    compare(schema, schema.replace('"raw"', '"scaled"'), 4, "REVIEW sensor::Reading", "serialization")
    compare(schema, schema.replace("Deserialize", "Serialize"), 4, "REVIEW sensor::Reading", "serialization")
    compare(schema, schema.replace("Deserialize", "StrictDeserialize"), 4, "REVIEW sensor::Reading", "serialization")

    bounded = """module sensor
const LIMIT = 2
public struct Tag:
    name: Text
    invariant name.scalar_length() <= LIMIT
"""
    compare(bounded, bounded.replace("LIMIT = 2", "LIMIT = 1 + 1"), 0)
    compare(bounded, bounded.replace("LIMIT = 2", "LIMIT = 3"), 4, "changed struct invariants")

    framed = """module sensor
@derive(BinaryHeader)
public struct H:
    @body_length
    a: UInt[8]
    b: UInt[8]
"""
    compare(framed, framed.replace("@body_length", "@frame_length"), 4, "REVIEW sensor::H", "serialization")
    simple = framed.replace("    @body_length\n", "")
    compare(simple, framed, 4, "ADD sensor::frame_H", "ADD sensor::decoder_H", "ADD sensor::parse_frame_H", "ADD sensor::scan_frame_H")
    compare(framed, simple, 3, "BREAK sensor::frame_H", "BREAK sensor::decoder_H", "BREAK sensor::scan_frame_H")
    compare(framed, simple.replace("    b:", "    @body_length\n    b:"), 3, "REVIEW sensor::H", "BREAK sensor::frame_H  changed parameter names")

    symbolic = '''module sensor
const WIDTH = 2
@derive(BinaryHeader)
public struct Record:
    @body_length
    size: UInt[8]
    code: Array[UInt[8], WIDTH]
'''
    compare(symbolic, symbolic.replace(", WIDTH]", ", 2]"), 0)
    compare(symbolic, symbolic.replace("WIDTH = 2", "WIDTH = 3"), 3,
            "BREAK sensor::Record", "REVIEW sensor::decoder_Record  changed parameter defaults")

    prefix = '''module sensor
@derive(LengthPrefix)
@magic(b"XY")
public struct Prefix:
    size: UInt[32]
'''
    plain = prefix.replace("LengthPrefix", "BinaryHeader")
    compare(plain, prefix, 0, "ADD sensor::decoder_Prefix", "ADD sensor::frame_Prefix", "ADD sensor::scan_frame_Prefix")
    compare(prefix, plain, 3, "BREAK sensor::decoder_Prefix", "BREAK sensor::frame_Prefix", "BREAK sensor::scan_frame_Prefix")
    compare(prefix, prefix.replace("XY", "YZ"), 4, "REVIEW sensor::Prefix", "serialization")

    binary = '''module sensor
@derive(BinaryHeader)
@magic(b"T2")
public struct Batch:
    @count(UInt[16])
    readings: List[Int[16]]
'''
    compare(binary, binary, 0)
    for changed in [binary.replace("T2", "T3"), binary.replace("UInt[16]", "UInt[32]"),
                    binary.replace("    readings:", "    @little_endian\n    readings:")]:
        compare(binary, changed, 4, "REVIEW sensor::Batch", "serialization")

    dependent = '''module sensor
@derive(BinaryHeader)
public struct Batch:
    a: UInt[16]
    b: UInt[16]
    @count(a)
    readings: List[Int[16]]
    @length(b)
    note: Text
'''
    for changed in [dependent.replace("@count(a)", "@count(b)"),
                    dependent.replace("@length(b)", "@length(a)")]:
        compare(dependent, changed, 4, "REVIEW sensor::Batch", "serialization")

    nested = '''module sensor
@derive(BinaryHeader)
public struct Counts:
    a: UInt[16]
    b: UInt[16]
@derive(BinaryHeader)
public struct Batch:
    counts: Counts
    @count(counts.a)
    readings: List[Int[16]]
'''
    compare(nested, nested.replace("counts.a", "counts.b"), 4, "REVIEW sensor::Batch", "serialization")

    computed = nested.replace("counts.a", "counts.a * 4 - counts.b")
    for expr in ["counts.a * 2 - counts.b", "counts.a * 4 + counts.b", "counts.a * 4 - 1"]:
        compare(computed, nested.replace("counts.a", expr), 4, "REVIEW sensor::Batch", "serialization")

    compare(nested, nested.replace("@count", "@length"), 4, "REVIEW sensor::Batch", "serialization")

    fixed = '''module sensor
@derive(BinaryHeader)
public struct Sample:
    value: UInt[32]
'''
    compare(fixed, fixed.replace("    value:", "    @uleb128\n    value:"),
            4, "REVIEW sensor::Sample", "serialization")

    tagged = '''module sensor
public enum Reading:
    Temperature(value: Int[16])
    Other(data: Bytes)
@derive(BinaryHeader)
public struct Sample:
    kind: UInt[8]
    @switch(kind, 1: Temperature, _: Other)
    @length(UInt[8])
    value: Reading
'''
    compare(tagged, tagged.replace("1: Temperature", "2: Temperature"),
            4, "REVIEW sensor::Sample", "serialization")

    wrapped = '''module sensor
@derive(BinaryHeader)
public struct Sample:
    n: UInt[8]
@derive(BinaryHeader)
public struct Batch:
    @length(UInt[16])
    item: Sample
'''
    compare(wrapped, wrapped.replace("UInt[16]", "UInt[32]"), 4, "REVIEW sensor::Batch", "serialization")

    tail = '''module sensor
@derive(BinaryHeader)
public struct Batch:
    @rest
    bytes: Bytes
'''
    compare(tail, tail, 0)
    compare(tail.replace("@rest", "@length(UInt[16])"), tail, 3,
            "REVIEW sensor::Batch", "serialization", "BREAK sensor::scan_Batch")

    masked = '''module sensor
@derive(BinaryHeader)
public struct Sample:
    flags: UInt[8]
    @when(flags & 3, 1)
    value: Option[UInt[16]]
'''
    compare(masked, masked.replace("& 3", "& 0x03"), 0)
    compare(masked, masked.replace("& 3", "& 1"), 4, "REVIEW sensor::Sample", "serialization")

    compare(fixed, fixed.replace("    value:", "    @prefix_int\n    value:"),
            4, "REVIEW sensor::Sample", "serialization")

    extended = fixed.replace("    value:", "    @extended(8, 13, UInt[8], UInt[16])\n    value:")
    compare(extended, extended.replace("13,", "0x0d,"), 0)
    compare(extended, extended.replace("16])", "16], offset)"),
            4, "REVIEW sensor::Sample", "serialization")

    marked = fixed.replace("    value: UInt[32]", "    @until(255)\n    value: List[UInt[8]]\n    @rest\n    payload: Bytes")
    compare(marked, marked.replace("255", "0xff"), 0)
    compare(marked, marked.replace("255", "0"), 4, "REVIEW sensor::Sample", "serialization")
