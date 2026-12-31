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

    # A consuming write to a local list preserves the allocation. A removal
    # at the end opens one slot, usable by append or insert at length().
    revise = """function revise(x: UInt[8]) -> List[UInt[8]]:
    var items: List[UInt[8]] = [x, 2, 3]
    items[1] = x
    ignore items.remove_at(items.length() - 1)
    items.append(x)
    return items

assert revise(7).length() == 3
"""
    for operation in ("items.append(x)", "items.insert(items.length(), x)"):
        path.write_text(revise.replace("items.append(x)", operation))
        plan = check("--data-cost", copy, "revise", path)
        assert plan.count("proven in place | no old slots moved") == 3, plan
        assert "if insufficient space" not in plan
        assert "main.lsyn:2:" in reject(buffer, "revise", path)
        subprocess.run([cli, "build", "--data-cost", path, exe], check=True)
        for command in ([cli, "start-jit", "--data-cost", path], [exe]):
            report = subprocess.run(command, capture_output=True, text=True, check=True).stderr
            assert "slot buffers 1 | reserved 3 bytes | old slots copied 0 bytes" in report, report
            assert report.count("new slot buffers: 0") == 3, report

    # In-place shifts are still moves. Exhausting the spare slot also
    # invalidates the proof, even with no aliases.
    for original, replacement, line in (
        ("items.length() - 1", "1", 4),
        ("items.append(x)", "items.insert(0, x)", 5),
        ("items.append(x)", "items.append(x)\n    items.append(x)", 6),
        ("items[1] = x", "val old = items\n    items[1] = x\n    assert old[1] == 2", 4),
        ("items[1] = x", "val holder = [items]\n    items[1] = x\n    assert holder[0][1] == 2", 4),
    ):
        path.write_text(revise.replace(original, replacement))
        failure = reject(copy, "revise", path)
        assert f"main.lsyn:{line}:" in failure, failure
        if line == 5:
            assert "proven in place | suffix may shift" in check("--data-cost", path)

    # The final removal frees the slot buffer. Growing from empty cannot
    # move an old slot, but needs a new buffer.
    path.write_text(revise.replace("[x, 2, 3]", "[x]").replace("items[1] = x\n    ", "")
                    .replace("== 3", "== 1"))
    plan = check("--data-cost", copy, "revise", path)
    assert plan.count("proven in place") == 1, plan
    report = subprocess.run([cli, "start-jit", "--data-cost", path],
                            capture_output=True, check=True, text=True).stderr
    assert "slot buffers 2 | reserved 2 bytes | old slots copied 0 bytes" in report

    # There is spare capacity, but a second owner now needs the previous value.
    path.write_text(revise.replace("items.append(x)", """val snapshot = items
    items.append(x)
    assert snapshot.length() == 2"""))
    assert "main.lsyn:6:" in reject(copy, "revise", path)
    report = subprocess.run([cli, "start-jit", "--data-cost", path],
                            capture_output=True, check=True, text=True).stderr
    assert "new slot buffers: 1 | reserved 3 bytes | old slots copied 2 bytes" in report

    # A branch can replace the list by an equally long, full buffer.
    path.write_text(revise.replace("items.append(x)", """if x == 7:
        items = [x, x]
    items.append(x)"""))
    assert "main.lsyn:7:" in reject(copy, "revise", path)
    plan = check("--data-cost", path)
    assert "if insufficient space" in plan, plan

    # Exhaust both endpoints and all interior positions of small lists.
    # The first move is at removal unless it takes the last element.
    for size in range(1, 7):
        values = ", ".join(["x"] * size)
        for start in range(size):
            for end in range(size):
                path.write_text(f"""function revise(x: UInt[8]) -> List[UInt[8]]:
    var items: List[UInt[8]] = [{values}]
    ignore items.remove_at({start})
    items.insert({end}, x)
    return items
""")
                if start == end == size - 1:
                    check(copy, "revise", path)
                else:
                    failure = reject(copy, "revise", path)
                    line = 3 if start != size - 1 else 4
                    assert f"main.lsyn:{line}:" in failure, (size, start, end, failure)

    # Both arms leave a free slot, and the loop restores its incoming shape.
    stable = """function revise(x: UInt[8], flag: Bool) -> List[UInt[8]]:
    var items: List[UInt[8]] = [x, 2, 3]
    if flag:
        ignore items.remove_at(2)
    else:
        items[1] = x
        ignore items.remove_at(2)
    items.append(x)
    return items

function cycle(x: UInt[8]) -> List[UInt[8]]:
    var items: List[UInt[8]] = [x, 2, 3]
    for i in range(5):
        ignore items.remove_at(items.length() - 1)
        items.append(x)
    return items

assert revise(7, true).length() == 3
assert revise(7, false).length() == 3
assert cycle(7).length() == 3
"""
    path.write_text(stable)
    for name in ("revise", "cycle"):
        check(copy, name, path)
    plan = check("--data-cost", path)
    assert plan.count("proven in place | no old slots moved") == 6, plan

    def profiles():
        subprocess.run([cli, "build", "--data-cost", path, exe], check=True)
        for command in ([cli, "start-jit", "--data-cost", path], [exe]):
            yield subprocess.run(command, capture_output=True, text=True, check=True).stderr

    for report in profiles():
        assert "slot buffers 3 | reserved 9 bytes | old slots copied 0 bytes" in report, report
        assert "calls 5" in report

    # Later arrivals invalidate speculative facts: full buffer, duplicate
    # pins on a backedge, and a branch with equal length but no spare slot.
    unstable = """function repeated(x: UInt[8]) -> List[UInt[8]]:
    var items: List[UInt[8]] = [x, 2, 3]
    ignore items.remove_at(2)
    for i in range(2):
        items.append(x)
    return items

function loop_owner(x: UInt[8]) -> List[UInt[8]]:
    var items: List[UInt[8]] = [x, 2, 3]
    var snapshot: List[UInt[8]] = []
    for i in range(2):
        items[1] = x
        ignore snapshot.length()
        snapshot = items
    return items

function choice(x: UInt[8], flag: Bool) -> List[UInt[8]]:
    var items: List[UInt[8]] = [x, 2, 3]
    ignore items.remove_at(2)
    if flag:
        items = [x, x]
    items.append(x)
    return items

assert repeated(7).length() == 4
assert loop_owner(7).length() == 3
assert choice(7, true).length() == 3
"""
    path.write_text(unstable)
    for name, line in (("repeated", 5), ("loop_owner", 12), ("choice", 22)):
        assert f"main.lsyn:{line}:" in reject(copy, name, path)
    plan = check("--data-cost", path)
    assert plan.count("proven in place") == 2, plan
    for report in profiles():
        assert "old slots copied 7 bytes" in report and "index update (detach shared)" in report, report

    # The index must be the last position on all incoming edges.
    position = """function remove(x: UInt[8], flag: Bool) -> List[UInt[8]]:
    var items: List[UInt[8]] = [x, 2, 3]
    var pos: UInt[64] = 2
    if flag:
        pos = items.length() - 1
    ignore items.remove_at(pos)
    return items

assert remove(1, true).length() == 2
"""
    path.write_text(position)
    check(copy, "remove", path)
    path.write_text(position.replace("UInt[64] = 2", "UInt[64] = 1"))
    assert "main.lsyn:6:" in reject(copy, "remove", path)
    assert "suffix may shift" in check("--data-cost", path)

    # Same size and sole owner on the backedge, but now capacity is two.
    # An analysis that only compares lengths would certify the second append.
    path.write_text("""function reset_list(x: UInt[8]) -> List[UInt[8]]:
    var items: List[UInt[8]] = [x, 2, 3]
    ignore items.remove_at(2)
    for i in range(2):
        items.append(x)
        assert items[2] == x
        items = [x, x]
    return items

assert reset_list(7).length() == 2
""")
    assert "main.lsyn:5:" in reject(copy, "reset_list", path)
    for report in profiles():
        assert "new slot buffers: 1 | reserved 4 bytes | old slots copied 2 bytes" in report
