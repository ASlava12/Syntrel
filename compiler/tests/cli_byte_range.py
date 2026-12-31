"""Borrowed Bytes windows keep the original owner and use relative offsets."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, error=None):
    p = subprocess.run(args, capture_output=True, text=True)
    output = p.stdout + p.stderr
    if error:
        assert p.returncode and error in output, (args, output)
    else:
        assert not p.returncode, (args, output)
    return output


with tempfile.TemporaryDirectory() as directory:
    src = Path(directory) / "main.lsyn"
    app = Path(directory) / "app"
    src.write_text("""from std import fields

function port(borrow raw: Bytes) -> Option[UInt[64]]:
    return fields.decimal(raw, 1, 6, 1, 5)

function inspect(borrow raw: Bytes, start: UInt[64], stop: UInt[64]) -> UInt[8]:
    val part = borrow raw[start:stop]
    assert part.byte_length() == 3
    assert part[0] == 65
    assert part.get(2) == Some(67)
    assert part.get(3) == None
    assert part.get(-1) == None
    var i: UInt[64] = 0
    for byte in part:
        assert byte == part[i]
        i += 1
    assert i == 3
    for (position, byte) in enumerate(part):
        assert byte == part[position]
        i += 1
    assert i == 6
    return part[1]

assert inspect(b"01ABC34", 2, 5) == 66
assert port(b":00080/") == Some(80)
""")
    for name in ("inspect", "port"):
        run(cli, "check", "--no-blob-copy", name, src)
    for mode in ("start", "start-jit"):
        assert "Bytes slice" not in run(cli, mode, "--data-cost", src)
    run(cli, "build", "--data-cost", src, app)
    assert "Bytes slice" not in run(app)

    src.write_text("""function own(raw: Bytes) -> Bytes:
    val part = borrow raw[1:2]
    return part.to_bytes()

assert own(b"abc") == b"b"
var raw = b"abc"
val mid = borrow raw[1:2]
raw = b"x"
assert mid[0] == 98
assert mid.to_bytes() == b"b"
assert raw[0] == 120
val all = borrow raw[:]
assert all[0] == 120
val suffix = borrow raw[1:]
assert suffix.is_empty()
val prefix = borrow raw[:0]
assert prefix.get(0) == None
""")
    run(cli, "check", "--no-blob-copy", "own", src, error="E_BLOB_COPY")
    for mode in ("start", "start-jit"):
        report = run(cli, mode, "--data-cost", src)
        assert report.count("Bytes slice (output) | 1 bytes") == 2, report
    run(cli, "build", src, app)
    run(app)

    for line in ("return part", "val leak = [part]", "val leak = part[:]",
                 "val f: () -> UInt[8] effects [] = () => part[0]",
                 "ignore size(part)", "ignore part.to_list()", "var leak = part"):
        src.write_text("""function size(borrow raw: Bytes) -> UInt[64]:
    return raw.byte_length()

function leak(raw: Bytes) -> Bytes:
    val part = borrow raw[1:2]
    """ + line + ("" if line.startswith("return") else "\n    return raw") + "\n")
        run(cli, "check", src, error="E_ACCESS")

    for line in ("var part = borrow raw[:]", "val part = borrow raw[::2]", "val part = borrow raw"):
        src.write_text('val raw = b"abc"\n' + line + "\n")
        run(cli, "check", src, error="E_ACCESS")

    for bounds, error in (("2:1", "begins after"), ("1:4", "exceeds source"),
                          ("1:18446744073709551615", "exceeds source"), ("1:2", "index 1, length 1")):
        src.write_text(f'val part = borrow b"abc"[{bounds}]\nassert part[1] == 99\n')
        for mode in ("start", "start-jit"):
            run(cli, mode, src, error=error)
    run(cli, "build", src, app)
    run(app, error="index 1, length 1")
