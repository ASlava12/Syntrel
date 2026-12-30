"""Compile-time dimensions across specialization, nested shapes, and bare metal."""
from pathlib import Path
import subprocess
import sys
import tempfile

example = Path(__file__).resolve().parents[2] / "examples/working/array_lengths.lsyn"
source = example.read_text() + """
const WIDTH = 5
type Row = Array[UInt[64], WIDTH]
function make[T, comptime N: UInt[64]](value: T) -> Array[T, N]:
    return array.fill(value, N)

function flags[comptime N](borrow xs: Array[UInt[64], N]) -> Array[Bool, N]:
    val result: Array[Bool, N] = array.fill(true)
    return result

function shape[T, comptime R, comptime C](x: Array[Array[T, C], R]) -> (UInt[64], UInt[64]):
    return (R, C)

@test
function lengths():
    assert demo() == 50
    val xs: Row = array.fill(4 as UInt[64], 5)
    assert selected_sum(xs, flags(xs)) == 20
    val empty: Array[Bool, 0] = make(false)
    assert reversed(empty) == empty
    val text: Array[Text, 2] = make("ok")
    assert reversed::[Text](text) == text
    assert shape(array.fill(xs, 2)) == (2, 5)
    assert shape(array.fill(xs, 3)) == (3, 5)
    assert shape(array.fill(xs, 2)) == (2, 5)
"""


def run(*args, error=None):
    result = subprocess.run([sys.argv[1], *args], text=True, capture_output=True)
    output = result.stdout + result.stderr
    if error is None:
        assert result.returncode == 0, output
    else:
        assert result.returncode != 0 and error in output, output
    return output


with tempfile.TemporaryDirectory() as folder:
    path = Path(folder) / "lengths.lsyn"
    path.write_text(source)
    for mode in ("--both", "--aot"):
        run("test", mode, path)
    if "riscv64-none\t" in run("targets"):
        report = run("emit-object", example, "demo", Path(folder) / "example.o",
                     "riscv64-none", "--stack-guard", "--report")
        assert "runtime" not in report and "undefined" not in report, report
        assert "array_checks_elided\t5\n" in report, report
    for body, error in [
        ("val x = selected_sum(array.fill(2 as UInt[64], 3), array.fill(true, 4))",
         "expected Array[Bool, 3], found Array[Bool, 4]"),
        ("val x = make(true)", "cannot infer generic parameter 'N'"),
        ("val x = make::[Bool, Array[Unit, 2]](true)", "Array lengths are inferred"),
    ]:
        path.write_text(source + "\nfunction bad():\n    " + body + "\n")
        diagnostic = run("check", path, error=error)
        if "cannot infer" in error:
            assert "or ::[...]" not in diagnostic, diagnostic
        if "expected Array" in error:
            assert "inferred 'N' from this argument" in diagnostic, diagnostic
    for params, error in [
        ("comptime N", "cannot be used as a type"),
        ("comptime N, T", "before inferred lengths"),
        ("comptime N: Bool", "has type UInt[64]"),
    ]:
        path.write_text(f"function bad[{params}](x: N) -> N:\n    return x\n")
        run("check", path, error=error)
