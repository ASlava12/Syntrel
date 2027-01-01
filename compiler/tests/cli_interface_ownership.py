"""Ownership modes across explicit, structural and inferred interface proofs."""
from itertools import product
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixture = Path(__file__).parent / "fixtures" / "interface_ownership.lsyn"
source = fixture.read_text()


def run(*args, error=None):
    p = subprocess.run(args, text=True, capture_output=True, timeout=30)
    assert p.returncode == int(error is not None), (args, p)
    if error:
        assert f"error[{error}]" in p.stderr, p
    else:
        assert not p.stderr, p
    return p.stderr


def spelling(mode):
    return f"'{mode}'" if mode else "by value"


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "contract.lsyn"
    app = Path(work) / "app"
    for mode in ("start", "start-jit"):
        run(cli, mode, fixture)
    run(cli, "build", "-O2", fixture, app)
    run(app)

    # Keep all other signature components identical. Shared supports all
    # five argument modes, including the default with no explicit keyword.
    for expected, actual in product(("", "borrow", "inout", "take", "share"), repeat=2):
        src.write_text(f"""interface Use:
    function use(self: Self, {expected} arg: Shared[Int]) -> Int
struct Box:
    n: Int
impl Use for Box:
    function use(self: Self, {actual} arg: Shared[Int]) -> Int:
        return arg.get()
""")
        if expected == actual:
            run(cli, "check", src)
        else:
            error = run(cli, "check", src, error="E_INTERFACE")
            assert f"Parameter 'arg' expects {spelling(expected)}, found {spelling(actual)}" in error, error
            assert "required method:" in error and "contract.lsyn:2:5" in error, error

    for old, new, code, detail in (
        ("add(inout self: Self, borrow other: Self) -> Unit:",
         "add(inout self: Self, take other: Self) -> Unit:", "E_INTERFACE",
         "Parameter 'other' expects 'borrow', found 'take'"),
        ("read(borrow self: Self, share extra: Shared[Int]) -> Int:",
         "read(take self: Self, share extra: Shared[Int]) -> Int:", "E_INTERFACE",
         "Parameter 'self' expects 'borrow', found 'take'"),
        ("increase(inout a, b)", "increase(inout a, a)", "E_ACCESS", "conflicting place reserved here"),
        ("return T.finish(take value)", "return value.finish()", "E_ACCESS", "explicit qualified call"),
        ("return T.finish(take value)", "ignore T.finish(take value)\n    return T.finish(take value)",
         "E_MOVE", "ownership transferred here"),
        ("assert extract(take a) == 3", "assert extract(take a) == 3\nassert a.n == 3",
         "E_MOVE", "ownership transferred here"),
        ("T.finish(take value)", "T.add(take value)", "E_ACCESS", "no method 'add' with a 'take self'"),
    ):
        assert source.count(old) == 1, old
        src.write_text(source.replace(old, new))
        error = run(cli, "check", src, error=code)
        assert detail in error, error

    src.write_text("""interface Read:
    function get(borrow self: Self) -> Int
interface Drain:
    function get(take self: Self) -> Int
interface Both extends Read, Drain:
    function other(self: Self) -> Int
""")
    error = run(cli, "check", src, error="E_INTERFACE")
    assert "Parameter 'self' has conflicting modes 'borrow' and 'take'" in error, error
    assert "contract.lsyn:2:5" in error and "contract.lsyn:4:5" in error, error
