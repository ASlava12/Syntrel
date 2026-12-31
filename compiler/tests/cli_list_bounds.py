"""Static checks of native list slot buffers and movement of old slots."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
edge = Path(__file__).resolve().parents[2] / "examples/edge/src/http1_request.lsyn"
copy = "--no-list-copy"
buffer = "--no-list-buffer"


def check(*args, error=None):
    p = subprocess.run([cli, "check", *args], capture_output=True, text=True)
    if error:
        assert p.returncode and error in p.stderr, (args, p.stdout, p.stderr)
    else:
        assert not p.returncode, (args, p.stdout, p.stderr)
    return p.stdout + p.stderr


def reject(flag, name, path):
    return check(flag, name, path, error="E_LIST_COPY" if flag == copy else "E_LIST_BUFFER")


result = check(copy, "parse_line", buffer, "parse_line", "--no-blob-copy", "parse_line", edge)
assert result.count("functions checked: 3") == 3, result
for flag in (copy, buffer):
    check(flag, "parse_line", flag, "parse_line", edge, error="E_ARGUMENT")
    check(flag, "--data-cost", edge, error="E_ARGUMENT")
    check(flag, "missing", edge, error="E_FUNCTION")

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "main.lsyn"
    path.write_text("""function count(borrow xs: List[Int]) -> UInt[64]:
    return xs.length()

function make(x: Int) -> List[Int]:
    return [x, x]

function first(x: Int) -> List[Int]:
    var xs: List[Int] = []
    xs.append(x)
    return xs

function empty() -> List[Int]:
    return []

function crop(borrow xs: List[Int]) -> List[Int]:
    return xs[1:]

function take_tail(borrow xs: List[Int]) -> List[Int]:
    return crop(xs)

function rebuild(borrow x: Bytes) -> Bytes:
    return x[0:1] + x[1:]
""")
    for flag in (copy, buffer):
        for name in ("count", "empty", "rebuild"):
            check(flag, name, path)
        failure = reject(flag, "take_tail", path)
        assert "slice" in failure and "called from take_tail" in failure and "main.lsyn:16:" in failure, failure
    check(copy, "make", buffer, "count", path)
    assert "buffer" in reject(buffer, "make", path)
    check(copy, "first", path)
    reject(buffer, "first", path)
    check("--no-blob-copy", "rebuild", path, error="E_BLOB_COPY")

    for update in ("xs.append(1)", "xs.insert(0, 1)", "ignore xs.remove_at(0)", "xs[0] = 3"):
        path.write_text(f"""function update(inout xs: List[Int]):
    {update}
""")
        for flag in (copy, buffer):
            failure = reject(flag, "update", path)
            assert "main.lsyn:2:" in failure and update in failure, failure

    path.write_text("""function inline_array(x: UInt[8]) -> Array[UInt[8], 3]:
    return array.fill(x, 3)

function big_array(x: UInt[8]) -> Array[UInt[8], 4096]:
    return array.fill(x, 4096)
""")
    check(copy, "inline_array", buffer, "inline_array", path)
    check(copy, "big_array", path)
    assert "indirect array" in reject(buffer, "big_array", path)

    path.write_text("""function invoke(f: (Int) -> Int effects []) -> Int:
    return f(1)
""")
    for flag in (copy, buffer):
        assert "indirect call" in reject(flag, "invoke", path)

    # The first append allocates storage without moving old slots. A retained
    # snapshot forces grow to detach and copy two one-byte slots.
    path.write_text("""function first(x: UInt[8]) -> List[UInt[8]]:
    var items: List[UInt[8]] = []
    items.append(x)
    return items

function grow(inout items: List[UInt[8]]):
    items.append(3)

var values = first(1)
values.append(2)
val retained = values
grow(inout values)
assert retained.length() == 2 and values.length() == 3
""")
    check(copy, "first", path)
    assert "main.lsyn:3:" in reject(buffer, "first", path)
    for flag in (copy, buffer):
        assert "main.lsyn:7:" in reject(flag, "grow", path)
    exe = path.with_name("slots")
    subprocess.run([cli, "build", "--data-cost", path, exe], check=True)
    for command in ([cli, "start-jit", "--data-cost", path], [exe]):
        report = subprocess.run(command, capture_output=True, text=True, check=True).stderr
        assert "new slot buffers: 1 | reserved 1 bytes | old slots copied 0 bytes" in report, report
        assert "append (detach shared)" in report
        assert "new slot buffers: 1 | reserved 3 bytes | old slots copied 2 bytes" in report, report
