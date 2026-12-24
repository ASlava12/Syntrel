"""Interpolation preserves order, early exit and output over multiple ABI joins."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "format.lang"
    app = Path(work) / "app"
    fields = "{step(inout i, stop)?}" * 513
    src.write_text('''function step(inout i: Int, stop: Int) -> Result[Int, Bool]:
    i += 1
    if i == stop:
        return Err(true)
    return Ok(i)

function render(inout i: Int, stop: Int) -> Result[Text, Bool]:
    return Ok(f"''' + fields + '''")

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    var i = 0
    match render(inout i, 257):
        case Err(reason):
            assert reason
        case Ok(_):
            assert false
    assert i == 257
    i = 0
    match render(inout i, 0):
        case Ok(text):
            stdout.write_line(text)?
        case Err(_):
            assert false
    assert i == 513
    return Ok(ExitStatus(0))
''')
    expected = "".join(map(str, range(1, 514))) + "\n"
    subprocess.run([cli, "build", src, app], check=True, timeout=90)
    for cmd in ([cli, "start", src], [cli, "start-jit", src], [app]):
        assert subprocess.check_output(cmd, text=True, timeout=90) == expected
