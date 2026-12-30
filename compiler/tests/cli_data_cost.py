"""Static data plans, observed work and diagnostics must agree on source sites."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
lesson = Path(__file__).resolve().parents[2] / "docs/tutorial/examples/data_cost.lsyn"


def run(*args, error=None):
    p = subprocess.run([cli, *args], input="", text=True, capture_output=True, timeout=15)
    if error:
        assert p.returncode and error in p.stderr, (args, p)
    else:
        assert p.returncode == 0, (args, p)
    return p.stdout, p.stderr


assert "--data-cost" in run("--help", "start")[0]
assert "--data-cost" in run("--help", "check")[0]
assert run("start", lesson) == ("", "")
assert not run("check", lesson)[1]
plan = run("check", "--data-cost", lesson)[1]
assert "materialize" in plan and "previous value used here" in plan
assert "data_cost.lsyn:6:5" in plan and "data_cost.lsyn:7:12" in plan
assert "append: reuse" in plan
slow = run("start", "--data-cost", lesson)[1]
assert "list work: 744" in slow
assert "append (reuse) | 320 bytes | calls 8 | max 40" in slow
assert "append (materialize) | 392 bytes | calls 1" in slow
assert "items.append(8)" in slow and "at:" in slow
assert slow == run("start", "--data-cost", lesson)[1]
for opts in ([], ["--data-cost"], ["--data-cost", "--trace"]):
    out, err = run("start", *opts, "--list-work-bytes", "392", lesson, error="E_LIMIT")
    assert not out and "needs 392 logical bytes, 40 remaining" in err
    assert "previous value used here" in err and "before.length()" in err
    assert ("Data cost (partial)" in err) == bool(opts)
    if opts:
        assert "list work: 352" in err and "called from:" in err
run("start", "--data-cost", "--data-cost", lesson, error="duplicate --data-cost")
run("check", "--session", "--data-cost", lesson, error="E_ARGUMENT")
run("start-jit", "--data-cost", lesson, error="E_ARGUMENT")

with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "main.lsyn"
    source.write_text(lesson.read_text().replace("before.length()", "before")
                      .replace("val before = items", "val before = items.length()"))
    cheap = run("check", "--data-cost", source)[1]
    assert cheap.count("append: reuse") == 2 and "materialize" not in cheap
    assert "list work: 392" in run("start", "--data-cost", "--list-work-bytes", "392", source)[1]

    source.write_text("""function aliases():
    var a = [1, 2]
    val nested = [a]
    a.append(3)
    assert nested[0] == [1, 2]
aliases()
""")
    assert "otherwise detach" in run("check", "--data-cost", source)[1]
    assert "append (detach shared)" in run("start", "--data-cost", source)[1]

    source.write_text("""function build():
    var text = ""
    var data = b""
    for i in range(8):
        text = text + "я"
        data = data + b"x"
    val piece = text[2:4]
    assert data[3:7].byte_length() == 4
    ignore stdout.write_line("-".join([piece, "ok"]))
build()
""")
    out, plan = run("check", "--data-cost", source)
    assert "яя-ok" not in out and "concat:" in plan
    out, costs = run("start", "--data-cost", source)
    assert out == "яя-ok\n"
    for row in ("Text concat (output) | 72 bytes | calls 8 | max 16",
                "Bytes concat (output) | 36 bytes", "Text join (output) | 7 bytes",
                "Text slice (output) | 4 bytes", "Bytes slice (output) | 4 bytes"):
        assert row in costs, costs
    for value, pos, size in [('"я🌱"', "3", "2 Unicode scalars"), ('b"abc"', "5", "3"),
                             ("[1, 2]", "-1", "2"), ("[1]", "18446744073709551616", "1")]:
        source.write_text(f"function at(pos: Int):\n    val data = {value}\n    ignore data[pos]\nat({pos})\n")
        err = run("start", source, error="E_INDEX")[1]
        assert f"index {pos}, length {size}" in err and "main.lsyn:3:" in err, err

    source.write_text('var a = [1]\n' + 'a.append(1)\n' * 24)
    assert "showing 20 of 24 sites" in run("check", "--data-cost", source)[1]
    assert "showing 10 of 25 sites" in run("start", "--data-cost", source)[1]

    branch = lesson.with_name("data_cost_branch.lsyn")
    for report in (run("check", "--data-cost", branch)[1],
                   run("start", "--list-work-bytes", "152", branch, error="E_LIMIT")[1]):
        for marker in (":7:5", ":9:16", ":2:12", "previous value may be used here",
                       "parameter used here", "save length()"):
            assert report.count(marker) == 1, report
    run("start", branch)
    source.write_text(branch.read_text().replace("change(true)", "change(false)"))
    run("start", source)

    source.write_text(branch.read_text().replace("val before = xs", "val before = xs.length()")
                      .replace("read_size(before)", "before"))
    costs = run("start", "--data-cost", "--list-work-bytes", "152", source)[1]
    assert "append (reuse) | 40 bytes" in costs and "list work: 152" in costs, costs

    source.write_text(branch.read_text().replace("    xs.append(3)\n    if flag:",
                      "    if flag:\n        xs.append(3)\n    else:").replace("    assert xs.length() == 3", ""))
    plan = run("check", "--data-cost", source)[1]
    assert "previous value" not in plan and "save length()" not in plan, plan

    relay = """function relay(borrow items: List[UInt[64]]) -> UInt[64]:
    return read_size(items)

"""
    source.write_text(branch.read_text().replace("function change", relay + "function change")
                      .replace("read_size(before)", "relay(before)").replace("snapshot.length()", "snapshot[1]"))
    plan = run("check", "--data-cost", source)[1]
    assert "return read_size(items)" in plan and "return snapshot[1]" in plan and "save length()" not in plan, plan
    run("start", source)

    source.write_text(branch.read_text().replace("snapshot.length()", "read_size(snapshot)"))
    plan = run("check", "--data-cost", source)[1]
    assert plan.count("return read_size(snapshot)") == 1, plan

    source.write_text("""function change(count: UInt[64]):
    var xs: List[UInt[64]] = [1, 2]
    val before = xs
    xs.append(3)
    for i in range(0 as UInt[64], count):
        assert xs.length() == 3
    assert before.length() == 2

change(0)
change(1)
change(12)
""")
    run("start", source)
    for report in (run("check", "--data-cost", source)[1],
                   run("start", "--list-work-bytes", "152", source, error="E_LIMIT")[1]):
        assert report.count("assert before.length() == 2") == 1 and "save length()" in report, report
