"""A Text receiver extension changes only the module declaring it."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, stdin="", output="", error=None):
    p = subprocess.run([*args], cwd=root, input=stdin, text=True, capture_output=True, timeout=30)
    assert p.returncode == int(error is not None) and p.stdout == output, p
    assert (f"error[{error}]" in p.stderr if error else not p.stderr), p


def execute(program):
    src.write_text(program)
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, app)
    run(app)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    src, app = root / "main.lsyn", root / "app"
    custom = """extend Text:
    function contains(self: Self, part: Text) -> Bool:
        return false
    function label(self: Self) -> Text:
        return "root"
"""
    execute(custom + """const LOCAL = "abc".contains("a")
assert not LOCAL
assert "x".label() == "root"
""")
    execute("""from std import text
extend Text:
    function trim(self: Self) -> Int:
        return 42
const LOCAL_TRIM = " x ".trim()
const STANDARD_TRIM = text.trim(" x ")
assert LOCAL_TRIM == 42
assert STANDARD_TRIM == "x"
assert text.trim(" y ") == "y"
""")
    execute("""from std import text, list
extend Text:
    function find_byte_offset(self: Self) -> Int:
        return 10
    function rfind_byte_offset(self: Self) -> Int:
        return 20
    function slice_bytes(self: Self) -> Int:
        return 42
assert "x".find_byte_offset() == 10
assert "x".rfind_byte_offset() == 20
assert list.collect(text.rsplit("a::猫", "::")) == ["猫", "a"]
assert "x".slice_bytes() == 42
assert list.collect(text.split("a::猫", "::")) == ["a", "猫"]
""")
    # Same names and different signatures in two independent dependencies.
    for name in ("alpha", "beta"):
        (root / f"{name}.lsyn").write_text(f"""module {name}
from std import text
const MARK = "abc".contains("a")
extend Text:
    function contains(self: Self, part: Text) -> Text:
        return "{name}"
    function label(self: Self) -> Text:
        return self.contains("")
function decorated[T](s: Text, value: T) -> (Text, T):
    return (s.label(), value)
public function read(s: Text) -> Text:
    assert decorated(s, 7) == (MARK, 7)
    assert text.contains(s, "a")
    assert s.label() == MARK
    return s.contains("a")
""")
    imports = """from std import text
from alpha import read as first
from beta import read as second
"""
    calls = """assert first("abc") == "alpha"
assert second("abc") == "beta"
assert text.contains("abc", "a")
"""
    execute(imports + calls + 'assert "abc".contains("a")\n')
    execute(imports + """extend Text:
    function contains(self: Self, part: Text) -> Bool:
        return text.contains(self.ascii_lower(), part.ascii_lower())
const UPPER = "ABC".contains("a")
assert UPPER
assert not text.contains("ABC", "a")
""")
    execute(imports + custom + calls + 'assert not "abc".contains("a")\nassert "x".label() == "root"\n')
    for name in ("starts_with", "ends_with", "strip_prefix", "strip_suffix", "contains", "split_once", "rsplit_once"):
        src.write_text(f'''from std import text
extend Text:
    function {name}(self: Self) -> Int:
        return 42
const VALUE = "abc".{name}()
assert VALUE == 42
ignore text.{name}("abc", "a")
''')
        run(cli, "start", src)
    execute('''extend Bytes:
    function split_once(self: Self) -> Bytes:
        return self
assert b"abc".split_once() == b"abc"
''')
    for program, error in [
        (imports + 'ignore "abc".label()\n', "E_NAME"),
        (imports + custom + custom, "E_INTERFACE"),
        (imports + custom.replace("part: Text", "part: Bool") + 'ignore "abc".contains("a")\n', "E_TYPE"),
        (imports + custom.replace("function label", "public function label"), "E_MODULE"),
        (imports + custom.replace("function label(self: Self)", "function label()"), "E_MODULE"),
        (imports + custom.replace("function label", "function byte_length"), "E_INTERFACE"),
    ]:
        src.write_text(program)
        run(cli, "check", src, error=error)

    # Adding imports must preserve methods from earlier cells and vice versa.
    repl = custom + '\n'
    for flags in ([], ["--jit"]):
        for cells in (repl + imports, imports + repl):
            run(cli, "repl", *flags, stdin=cells + '''"abc".contains("a")
text.contains("abc", "a")
first("abc")
second("abc")
:help "abc".contains
:complete "abc".lab
"abc".label()
:reset
"abc".contains("a")
''', output='''false
true
"alpha"
"beta"
function contains(self: Self, part: Text) -> Bool:
label
"root"
true
''')

    # Keep the caller byte-for-byte identical as a method appears and disappears.
    base = imports + '''function match_word(word: Text) -> Bool:
    return word.contains("o")
'''
    incompatible = '''extend Text:
    function contains(self: Self, part: Text) -> Text:
        return part
'''
    src.write_text(base)
    with subprocess.Popen([cli, "check", "--session", src], cwd=root, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as session:
        try:
            for i, (extra, want) in enumerate([("", "OK:"), ("", "OK:"), (incompatible, "error[E_TYPE]"),
                                                (custom, "OK:"), ("", "OK:")]):
                if i:
                    src.write_text(base + extra)
                    session.stdin.write("\n")
                    session.stdin.flush()
                line = next((s for s in session.stdout if s.startswith(("OK:", "error["))), "")
                assert line.startswith(want), (i, line)
                if i == 1:
                    assert "0 checked" in line, line
                if i == 2:
                    run(cli, "check", src, error="E_TYPE")
        finally:
            session.communicate(":quit\n", timeout=10)
