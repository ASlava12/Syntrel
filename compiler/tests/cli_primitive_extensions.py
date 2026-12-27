"""Private receiver methods are resolved by module and concrete primitive type."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, stdin="", output="", error=None):
    p = subprocess.run(args, cwd=root, input=stdin, text=True, capture_output=True, timeout=30)
    assert p.returncode == int(error is not None) and p.stdout == output, p
    assert (f"error[{error}]" in p.stderr if error else not p.stderr), p


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    src, app = root / "main.lsyn", root / "app"
    types = [
        ("UInt[8]", "1"), ("UInt[16]", "1"), ("Int[8]", "1"), ("Int", "1"),
        ("Wrapping[UInt[8]]", "1"), ("Saturating[UInt[8]]", "1"), ("Float[32]", "1.5"), ("Float[64]", "1.5"),
        ("Bool", "true"), ("Char", "'ё'"), ("Bytes", 'b"x"'), ("Unit", "noop()"),
    ]
    for name in ("alpha", "beta"):
        (root / f"{name}.lsyn").write_text(f'''module {name}
extend UInt[8]:
    function tag(self: Self) -> Text:
        return "{name}"
public function describe(data: Bytes) -> Text:
    return data[0].tag()
''')
    imports = """from alpha import describe as first
from beta import describe as second
"""
    program = imports + """function noop():
    pass
const EARLY = b"a"[0].tag()
assert EARLY == "UInt[8]"
assert first(b"x") == "alpha"
assert second(b"x") == "beta"
"""
    for i, (kind, literal) in enumerate(types):
        program += f'''extend {kind}:
    function tag(self: Self) -> Text:
        return "{kind}"
val v{i}: {kind} = {literal}
assert v{i}.tag() == "{kind}"
'''
    src.write_text(program)
    for mode in ("start", "start-jit"):
        run(cli, mode, src)
    run(cli, "build", src, app)
    run(app)

    method = '''extend UInt[8]:
    function tag(self: Self) -> Text:
        return "byte"
'''
    for snippet, error in [
        ('ignore b"x"[0].tag()', "E_NAME"),
        (method + 'val n: Int[8] = 1\nignore n.tag()', "E_NAME"),
        (method + 'val n: Wrapping[UInt[8]] = 1\nignore n.tag()', "E_NAME"),
        ("type Byte = UInt[8]\n" + method + method.replace("UInt[8]", "Byte"), "E_INTERFACE"),
        (method + method, "E_INTERFACE"),
        (method.replace("function tag", "public function tag"), "E_MODULE"),
        (method.replace("tag(self: Self)", "tag()"), "E_MODULE"),
        (method.replace("tag", "try_as"), "E_INTERFACE"),
        (method.replace("UInt[8]", "Bytes").replace("tag", "find"), "E_INTERFACE"),
    ]:
        src.write_text(imports + snippet + "\n")
        run(cli, "check", src, error=error)

    for flags in ([], ["--jit"]):
        run(cli, "repl", *flags, stdin=imports + method + '''
:complete :help UInt.ta
:help UInt.tag
:help b"x"[0].tag
:complete b"x"[0].ta
:complete (1 as UInt[16]).ta
b"x"[0].tag()
first(b"x")
second(b"x")
''', output='''tag
function tag(self: Self) -> Text:
Self = UInt[8]
function tag(self: Self) -> Text:
tag
"byte"
"alpha"
"beta"
''')
        # Resolve the receiver through a chain of aliases, including generic methods.
        run(cli, "repl", *flags, stdin=imports + '''type Byte = UInt[8]
type Octet = Byte
extend Octet:
    function tagged[T](self: Self, label: T) -> (Self, T):
        return (self, label)

val byte: Byte = 65
:complete byte.tag
:complete b"A"[0].tag
:complete (65 as UInt[16]).tag
:help byte.tagged
byte.tagged(3)[1]
:reset
:complete b"A"[0].tag
''', output='''tagged
tagged
function tagged[T](self: Self, label: T) -> (Self, T):
3
''')

    # Editing only the receiver type must invalidate the unchanged caller.
    base = imports + '''function read(data: Bytes) -> Text:
    return data[0].tag()
'''
    src.write_text(base + method)
    with subprocess.Popen([cli, "check", "--session", src], cwd=root, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as session:
        try:
            for i, kind in enumerate(("UInt[8]", "UInt[8]", "UInt[16]", "Int[8]", "UInt[8]")):
                if i:
                    src.write_text(base + method.replace("UInt[8]", kind))
                    session.stdin.write("\n")
                    session.stdin.flush()
                line = next((s for s in session.stdout if s.startswith(("OK:", "error["))), "")
                if kind == "UInt[8]":
                    assert line.startswith("OK:"), line
                    if i == 1:
                        assert "0 checked" in line, line
                else:
                    assert line.startswith("error[E_NAME]") and "tag" in line, line
                    run(cli, "check", src, error="E_NAME")
        finally:
            session.communicate(":quit\n", timeout=10)
