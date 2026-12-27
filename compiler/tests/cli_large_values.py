"""Cross the former per-value ceilings without changing the execution policy."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, error=None):
    p = subprocess.run(args, capture_output=True, timeout=60)
    assert p.returncode == int(error is not None) and not p.stdout, p
    assert (error in p.stderr if error else not p.stderr), p


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    path = root / "large"
    with path.open("wb") as stream:
        stream.seek(2**26 - 1)
        stream.write("💡".encode())
    source = root / "large.lsyn"
    source.write_text("""@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    val path = args[0]
    assert (files.read_bytes(path)?).byte_length() == 67108867
    assert (files.read_text(path)?).byte_length() == 67108867
    var records = 0
    for line in files.lines(path):
        val data = line?
        assert data.byte_length() == 67108867
        assert data.next_field_byte_range(67108863) == Some((67108863 as UInt[64], 67108867 as UInt[64]))
        assert data.prev_field_byte_range(data.byte_length()) == Some((0 as UInt[64], 67108867 as UInt[64]))
        records += 1
    assert records == 1
    var items: List[UInt[8]] = [7]
    for _ in range(0, 20):
        items = items + items
    items.append(9)
    assert items.length() == 1048577
    assert items[1048576] == 9
    return Ok(ExitStatus(0))
""")
    app = root / "app"
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        run(*cmd, path)
    run(cli, "start-jit", "--list-elements", "1048576", source, path,
        error=b"List exceeds element budget")

    # Opt-in test for machines with room for one contiguous 4 GiB Text.
    if "--wide" in sys.argv[2:]:
        with path.open("wb") as stream:
            stream.seek(2**32)
            stream.write(" 💡 ".encode())
        source.write_text("""@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    val data = files.read_text(args[0])?
    assert data.byte_length() == 4294967302
    assert data.next_field_byte_range(4294967296) == Some((4294967297 as UInt[64], 4294967301 as UInt[64]))
    assert data.prev_field_byte_range(data.byte_length()) == Some((4294967297 as UInt[64], 4294967301 as UInt[64]))
    assert data.trim_byte_range() == (0 as UInt[64], 4294967301 as UInt[64])
    return Ok(ExitStatus(0))
""")
        run(cli, "build", source, app)
        for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
            run(*cmd, path)
