"""Static data plans, observed work and diagnostics must agree on source sites."""
from itertools import product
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
assert "--data-cost" in run("--help", "start-jit")[0]
assert run("start-jit", lesson) == ("", "")
run("start-jit", "--data-cost", "--data-cost", lesson, error="duplicate --data-cost")

def logical_rows(report):
    return [line for line in report.splitlines()[1:] if not line.startswith(("    new slot buffers:", "    payload copied:", "  measured "))]


for example in (lesson, lesson.with_name("data_cost_branch.lsyn"), lesson.with_name("data_cost_calls.lsyn"),
                lesson.with_name("data_cost_loop.lsyn")):
    summary = run("start", "--data-cost", example)[1].splitlines()[1:]
    out, native = run("start-jit", "--data-cost", example)
    assert not out and "JIT totals" in native and logical_rows(native) == summary, native
    if example == lesson:
        assert "new slot buffers: 4 | reserved 120 bytes | old slots copied 56 bytes" in native, native
        assert "new slot buffers: 1 | reserved 72 bytes | old slots copied 64 bytes" in native, native
for example, limit, work, position in ((lesson, 392, 352, ":6:5"),
                                      (lesson.with_name("data_cost_calls.lsyn"), 224, 224, ":4:13")):
    out, err = run("start-jit", "--data-cost", "--list-work-bytes", str(limit), example, error="E_LIMIT")
    assert not out and "Data cost (partial) | JIT totals" in err and f"list work: {work} |" in err, err
    assert "called from:" in err and example.name + position in err, err
    completed, diagnostic = err.split("error[E_LIMIT]", 1)
    assert "append (materialize)" not in completed and "append (reuse)" in completed, err
    assert "logical bytes," in diagnostic, err
    if example == lesson:
        assert err.count("new slot buffers:") == 2 and "old slots copied 56 bytes" in err, err
        assert "new slot buffers: 0 | reserved 0 bytes" in err, err

with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "main.lsyn"
    # The common mode must use exactly the same passes, budgets and caches.
    example = lesson.with_name("optimize_data.lsyn")
    all_data = "--optimize-data"
    passes = ("--optimize-list-lengths", "--reserve-list-growth", "--reserve-blob-growth")
    # Show actionable savings only for an eligible, still-disabled pass.
    hint = "try --optimize-data:"
    plan = run("check", "--data-cost", example)[1]
    assert plan.count(hint) == 2, plan
    assert "save the old length and reserve once | with room for 64 slots, buffer allocations 64 -> 1, old slots copied 2016 -> 0" in plan, plan
    assert "reuse the growing prefix | if an exclusive reserve fits, copy 128 bytes, saving 4032 bytes" in plan, plan
    assert plan.index("optimize_data.lsyn:5:5") < plan.index(hint) < plan.index("optimize_data.lsyn:7:17") < plan.rindex(hint), plan
    original = run("start-jit", "--data-cost", example)[1]
    assert "new slot buffers: 64 | reserved 16640 bytes | old slots copied 16128 bytes" in original, original
    assert "payload copied: 4160 bytes | shared 0 bytes" in original, original
    assert "measured List | sites 2 | slot buffers 64 | reserved 16640 bytes | old slots copied 16128 bytes" in original, original
    assert "measured Text/Bytes | sites 2 | copied 4288 bytes | shared 0 bytes" in original, original
    assert "  measured " not in run("start", "--data-cost", example)[1]
    partial = run("check", "--data-cost", passes[0], passes[2], example)[1]
    assert partial.count(hint) == 1 and "buffer allocations 7 -> 1, old slots copied 63 -> 0" in partial, partial
    assert hint not in run("check", "--data-cost", all_data, example)[1]
    limited = run("check", "--data-cost", "--list-elements", "63", "--blob-bytes", "63", example)[1]
    assert "exceeds --list-elements" in limited and "exceeds --blob-bytes" in limited and hint not in limited, limited
    suffix = run("check", "--data-cost", lesson.with_name("bytes_range_cost.lsyn"))[1]
    assert "reuse the growing suffix | if an exclusive reserve fits, copy 9 bytes, saving 15 bytes" in suffix, suffix
    seeded = run("check", "--data-cost", lesson.with_name("list_range_buffers.lsyn"))[1]
    assert "buffer allocations 3 -> 1, old slots copied 21 -> 3" in seeded, seeded
    for program in (
            "var a = [1]\nfor i in range(8):\n    val old = a\n    a.append(2)\n    assert old[0] == 1\n",
            'var x = ""\nvar held: List[Text] = []\nfor i in range(8):\n    held.append(x)\n    x = x + "a"\n',
            "var a: List[UInt[64]] = []\nfor i in range(131073):\n    a.append(1)\n",
            'var s = ""\nfor i in range(1):\n    s = s + "a"\n',
            'var s = ""\nfor i in range(3):\n    s = s + ""\n'):
        source.write_text(program)
        result = run("check", "--data-cost", source)[1]
        assert "reuse the growing" not in result and "save the old length and reserve" not in result, result
        if "held" not in program:
            assert hint not in result, result

    for mode in ("check", "start", "start-jit", "build"):
        assert all_data in run("--help", mode)[0]
        run(mode, all_data, all_data, example, error="duplicate --optimize-data")
    assert run("check", all_data, example)[1] == ""
    for mode in ("check", "start", "start-jit"):
        flags = passes[:1] if mode == "start" else passes
        expected = run(mode, *flags, "--data-cost", example)
        assert expected == run(mode, all_data, "--data-cost", example)
        assert expected == run(mode, "--data-cost", *flags, all_data, example)
        assert expected == run(mode, all_data, *flags, "--data-cost", example)
        if mode == "check":
            assert "entry list work: 2208 logical bytes" in expected[1]
            assert "if 64 slots fit" in expected[1] and "with exclusive reserve: 128" in expected[1]
            assert "fallback: if the buffer" in expected[1] and "possible quadratic work" not in expected[1]
        else:
            assert run(mode, all_data, example) == ("", "")
            assert "list work: 72800 |" in run(mode, "--data-cost", example)[1]
            for budget, limit, site in (("--list-work-bytes", "2207", ":5:5"), ("--blob-bytes", "63", ":7:17")):
                error = run(mode, all_data, budget, limit, example, error="E_LIMIT")
                assert f"optimize_data.lsyn{site}" in error[1], error
                assert error == run(mode, *flags, budget, limit, example, error="E_LIMIT")
    output = Path(work) / "combined"
    def profile():
        report = subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr
        assert "list work: 2208 |" in report and "new slot buffers: 1 | reserved 512 bytes | old slots copied 0 bytes" in report, report
        assert "payload copied: 128 bytes | shared 4032 bytes" in report, report
        assert "measured List | sites 2 | slot buffers 1 | reserved 512 bytes | old slots copied 0 bytes" in report, report
        assert "measured Text/Bytes | sites 2 | copied 256 bytes | shared 4032 bytes" in report, report
        return report
    for level in ("-O0", "-O2"):
        run("build", level, *passes, "--data-cost", example, output)
        expected = profile()
        run("build", all_data, level, "--data-cost", example, output)
        assert profile() == expected
    for mode, extra, reused in (("check", [example], "0 checked"),
                                ("build", ["--data-cost", example, output], "AOT object reused")):
        result = subprocess.run([cli, mode, "--session", all_data, *extra], input="\n:quit\n",
                                check=True, capture_output=True, text=True, timeout=30)
        assert reused in result.stdout, result
    assert profile() == expected

    bounds = "E_INDEX if reached"
    def check_index_plan(program, failure, sources=1):
        source.write_text(program)
        assert not run("check", source)[1]
        plan = run("check", "--data-cost", source)[1]
        assert plan.count(bounds) == int(failure), (program, plan)
        assert plan.count("length computed here") == (sources if failure else 0), plan
        run("start", source, error="E_INDEX" if failure else None)
        return plan

    last = lesson.with_name("index_length.lsyn").read_text()
    check_index_plan(last, False)
    plan = check_index_plan(last.replace("count - 1", "count"), True)
    assert "main.lsyn:5:17" in plan and "main.lsyn:2:17" in plan, plan
    for expr in ("[1, 2]", "array.fill(1, 2)", '"я🌱"', 'b"abc"'):
        method = "scalar_length" if expr.startswith('"') else "byte_length" if expr.startswith('b') else "length"
        check_index_plan(f"val a = {expr}\nignore a[a.{method}()]\n", True)
    assert "byte length" in check_index_plan('val a = "🌱"\nignore a[a.byte_length()]\n', True)
    prefix = "var a = [1, 2]\nval n = a.length()\n"
    for operation in ("a[n] = 4", "ignore a.remove_at(n)", "val x = a.remove_at(n)\nignore x"):
        check_index_plan(prefix + operation + "\n", True)
    for operation in ("a.insert(n, 4)", "ignore a.get(n)", "ignore a[0:n]",
                      "a.append(3)\nignore a[n]", "val b = [1, 2, 3]\nignore b[n]"):
        check_index_plan(prefix + operation + "\n", False)
    loop = prefix + """var i = 0
while i < 2:
    if i > 0:
        ignore a[n]
    a.append(4)
    i = i + 1
"""
    check_index_plan(loop, False)
    check_index_plan(loop.replace("    a.append(4)\n", ""), True)
    branches = lesson.with_name("index_branches.lsyn").read_text()
    check_index_plan(branches, False)
    bad = branches.replace("count - 1", "count")
    plan = check_index_plan(bad, True, 2)
    assert plan.index("main.lsyn:3:17") < plan.index("main.lsyn:6:17"), plan
    assert "main.lsyn:7:17" in plan and plan.count("possible length computed here") == 2, plan
    # Keeping the old length after append makes one branch safe. The other
    # branch still fails at runtime, but a universal warning would be wrong.
    stale = bad.replace("        count = items.length()\n", "")
    source.write_text(stale)
    assert bounds not in run("check", "--data-cost", source)[1]
    run("start", source, error="E_INDEX")
    mixed = """function symbol(flag: Bool) -> Int:
    val text = "я🌱"
    var n = text.scalar_length()
    if flag:
        n = text.byte_length()
    ignore text[n]
    return 0

ignore symbol(true)
"""
    for flag in ("true", "false"):
        plan = check_index_plan(mixed.replace("symbol(true)", f"symbol({flag})"), True, 2)
        assert "at least the sequence length" in plan and "index equals" not in plan, plan
    refreshed = loop.replace("    i = i + 1", "    n = a.length()\n    i = i + 1").replace("val n", "var n")
    check_index_plan(refreshed, True, 2)
    many = bad.replace("    if add_one:\n        items.append(30)\n        count = items.length()\n",
                       "    if add_one:\n        count = items.length()\n" * 5)
    plan = check_index_plan(many, True, 4)
    assert "showing 4 of 6 length sources" in plan, plan
    # A late safe path must invalidate the warning even beyond the display cap.
    check_index_plan(many.replace("    return items[count]", "    if add_one:\n        count = 0\n    return items[count]")
                     .replace("assert last_value(true) == 30\nassert last_value(false) == 20", "ignore last_value(true)"), False)
    crowded = "var b = [0]\n" + "b.append(1)\n" * 24 + prefix + "ignore a[n]\n"
    assert "showing 20 of 25" in check_index_plan(crowded, True)

    growth = lesson.with_name("list_buffer_growth.lsyn").read_text()
    source.write_text(growth)
    assert "--list-elements" in run("--help", "check")[0]
    run("check", "--list-elements", "5", source, error="requires --data-cost")
    plan = run("check", "--data-cost", source)[1]
    assert "new buffer | reserve 3..4 slots | old slots copied 2" in plan, plan
    assert "if insufficient space | reserve 4..6 slots | old slots copied 3" in plan, plan
    assert "if insufficient space | reserve 5..8 slots | old slots copied 4" in plan, plan
    plan = run("check", "--list-elements", "5", "--data-cost", "--list-work-bytes", "197", source)[1]
    assert "reserve 5 slots | old slots copied 4" in plan and "exceeds" not in plan, plan
    plan = run("check", "--data-cost", "--list-elements", "4", source)[1]
    assert "main.lsyn:4:1" in plan and "exceeds --list-elements if reached: needs 5 elements, limit 4" in plan, plan
    assert "old slots copied 4" not in plan, plan
    for mode in ("start", "start-jit"):
        assert "main.lsyn:4:1" in run(mode, "--list-elements", "4", source, error="E_LIMIT")[1]
    # UInt[8] has one byte per slot. The middle append fits in spare space.
    output = Path(work) / "growth"
    run("build", "--list-elements", "5", "--data-cost", source, output)
    for report in (run("start-jit", "--data-cost", "--list-elements", "5", source)[1],
                   subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr):
        for size, copied in ((4, 2), (0, 0), (5, 4)):
            assert f"reserved {size} bytes | old slots copied {copied} bytes" in report, report
    for op, reserve, actual in (("items.insert(0, 7)", "3..4", 4), ("items = items + [7,8,9]", "5", 5)):
        source.write_text(f"var items: List[UInt[8]] = [1,2]\n{op}\nignore items\n")
        plan = run("check", "--data-cost", source)[1]
        assert f"new buffer | reserve {reserve} slots | old slots copied 2" in plan, plan
        report = run("start-jit", "--data-cost", source)[1]
        assert f"reserved {actual} bytes | old slots copied 2 bytes" in report, report
    # Equal lengths do not imply equal capacities after a control-flow join.
    source.write_text("""function choose(flag: Bool):
    var a = [1, 2]
    a.append(3)
    if flag:
        a = [4, 5, 6]
    a.append(7)
    assert a.length() == 4

choose(true)
choose(false)
""")
    plan = run("check", "--data-cost", source)[1]
    assert "if insufficient space" in plan and "new buffer | reserve 4" not in plan, plan
    source.write_text("var a = [1, 2]\nval old = a\na.append(3)\nignore old[0]\n")
    assert "new buffer | reserve 3 slots | old slots copied 2" in run("check", "--data-cost", source)[1]

    loop_program = lesson.with_name("list_work_range.lsyn").read_text()
    source.write_text(loop_program)
    assert "--list-work-bytes" in run("--help", "check")[0]
    run("check", "--list-work-bytes", "319", source, error="requires --data-cost")
    run("check", "--data-cost", "--list-work-bytes", "0", source, error="E_ARGUMENT")
    for args in (["--data-cost", "--list-work-bytes", "319"], ["--list-work-bytes", "319", "--data-cost"]):
        plan = run("check", *args, source)[1]
        assert "8 iterations | direct list updates: 320 logical bytes | exceeds --list-work-bytes 319" in plan, plan
    plan = run("check", "--data-cost", "--list-work-bytes", "320", source)[1]
    assert "entry list work: 352 logical bytes | exceeds --list-work-bytes 320" in plan, plan
    assert plan.count("exceeds") == 1, plan
    assert "exceeds" not in run("check", "--data-cost", "--list-work-bytes", "352", source)[1]
    # The initial empty list costs another 32 bytes outside this loop.
    for mode in ("start", "start-jit"):
        run(mode, "--list-work-bytes", "351", source, error="E_LIMIT")
        run(mode, "--list-work-bytes", "352", source)
    for spec, count, size in (("9, 0, -2", 5, 40), ("0, 7, 2", 4, 40), ("3, 3", 0, 0),
                              ("18446744073709551616, 18446744073709551620", 4, 48)):
        source.write_text(loop_program.replace("range(8)", f"range({spec})").replace("== 8", f"== {count}"))
        plan = run("check", "--data-cost", source)[1]
        assert f"{count} iterations | direct list updates: {count*size} logical bytes" in plan, plan
        observed = run("start", "--data-cost", source)[1]
        assert f"list work: {32+count*size} |" in observed, observed
    source.write_text(loop_program.replace("range(8)", "range(18446744073709551614)").replace("append(i)", "append(1)"))
    assert "737869762948382064560 logical bytes" in run("check", "--data-cost", source)[1]
    source.write_text(loop_program.replace("range(8)", "range(9223372036854775807, 9223372036854775809)"))
    assert "completed range" not in run("check", "--data-cost", source)[1]
    for body in ("if i == 2:\n        break\n    a.append(1)", "if i == 2:\n        a.append(1)",
                 "for j in range(2):\n        a.append(1)"):
        source.write_text(loop_program.replace("a.append(i)", body))
        plan = run("check", "--data-cost", "--list-work-bytes", "1", source)[1]
        assert "completed range" not in plan and "range appends:" not in plan and "exceeds" not in plan, plan
    source.write_text(loop_program.replace("a.append(i)", "a.append(1)\n    a.append(2)").replace("== 8", "== 16"))
    plan = run("check", "--data-cost", "--list-work-bytes", "639", source)[1]
    assert plan.count("completed range") == 1 and "640 logical bytes | exceeds" in plan, plan
    source.write_text("var a = [1, 2]\nfor i in range(3):\n    a[0] = 4\nignore a\n")
    plan = run("check", "--data-cost", "--list-work-bytes", "119", source)[1]
    assert "at least 120 logical bytes | exceeds" in plan, plan

    # A range summary follows the same list through the backedge. A reset
    # inside the loop invalidates the geometric model.
    double = lesson.with_name("list_range_buffers.lsyn").read_text()
    source.write_text(double)
    reserve = "--reserve-list-growth"
    for driver in ("check", "start-jit", "build"):
        assert reserve in run("--help", driver)[0]
    run("check", reserve, source, error="requires --data-cost")
    run("start-jit", reserve, reserve, source, error="duplicate --reserve-list-growth")
    plan = run("check", reserve, "--data-cost", source)[1]
    assert "range appends: 10 (if 13 slots fit) | new slot buffers: 1 | old slots copied 3" in plan, plan
    report = run("start-jit", reserve, "--data-cost", source)[1]
    assert "list work: 461 |" in report and "new slot buffers: 1 | reserved 13 bytes | old slots copied 3 bytes" in report, report
    assert "new slot buffers: 0 | reserved 0 bytes | old slots copied 0 bytes" in report, report
    assert "main.lsyn:4:5" in run("start-jit", reserve, "--list-elements", "8", source, error="E_LIMIT")[1]
    source.write_text(double.replace("range(5)", "range(0)").replace("== 13", "== 3"))
    assert "slots fit" not in run("check", reserve, "--data-cost", source)[1]
    assert run("start-jit", reserve, "--data-cost", source) == run("start-jit", "--data-cost", source)
    source.write_text(double)
    plan = run("check", "--data-cost", source)[1]
    assert plan.count("range appends:") == 1, plan
    assert "range appends: 10 (assuming doubling) | new slot buffers: 3 | old slots copied 21" in plan, plan
    plan = run("check", "--data-cost", "--list-elements", "8", source)[1]
    assert any("iteration 3, append 2 of 2 | limit 8:" in line and "main.lsyn:4:5" in line
               for line in plan.splitlines()), plan
    assert "range appends:" not in plan, plan
    for mode in ("start", "start-jit"):
        error = run(mode, "--list-elements", "8", source, error="E_LIMIT")[1]
        assert "main.lsyn:4:5" in error, error
    source.write_text(double.replace("    a.append(4)", "    a = [1]"))
    assert "range appends:" not in run("check", "--data-cost", source)[1]
    source.write_text(loop_program.replace("range(8)", "range(0)"))
    assert "new slot buffers: 0 | old slots copied 0" in run("check", "--data-cost", source)[1]
    source.write_text(loop_program.replace("range(8)", "range(5)").replace(
        "for i", "var b = [0,1,2]\nfor i").replace("a.append(i)", "a.append(i)\n    b.append(4)"))
    plan = run("check", "--data-cost", source)[1]
    assert "new slot buffers: 4 | old slots copied 7" in plan and "new slot buffers: 2 | old slots copied 9" in plan, plan

    def entry_work(program, count, exact=True, upper=None):
        source.write_text(program)
        plan = run("check", "--data-cost", "--list-work-bytes", str(count-1), source)[1]
        amount = str(count) if exact else f"at least {count}" if upper is None else f"{count} to {upper}"
        label = f"entry list work: {amount} logical bytes"
        assert label + f" | exceeds --list-work-bytes {count-1}" in plan, plan
        boundary = run("check", "--data-cost", "--list-work-bytes", str(count), source)[1]
        if upper is None:
            assert label + "\n" in boundary, boundary
        else:
            assert label + f" | may exceed --list-work-bytes {count}" in boundary, boundary
            assert "first over budget" not in plan + boundary, (plan, boundary)
            enough = run("check", "--data-cost", "--list-work-bytes", str(upper), source)[1]
            assert label + "\n" in enough, enough
        for mode in ("start", "start-jit"):
            profile = run(mode, "--data-cost", source)[1]
            actual = int(profile.split("list work: ")[1].split()[0])
            assert actual == count if exact else actual >= count, profile
            if upper is not None:
                assert actual <= upper, profile

    entry = lesson.with_name("list_work_entry.lsyn").read_text()
    entry_work(entry, 456)
    for limit, needed, left, site, caller, iteration in (
            (31, 32, 31, "2:28", "7:1", None),
            (32, 40, 0, "4:9", "7:1", 1),
            (151, 40, 39, "4:9", "7:1", 3),
            (152, 32, 0, "2:28", "8:1", None),
            (300, 40, 36, "4:9", "8:1", 3),
            (304, 112, 0, "9:13", None, None),
            (416, 40, 0, "10:1", None, None)):
        flags = ["--list-work-bytes", str(limit)]
        plan = run("check", "--data-cost", *flags, source)[1]
        observed = run("start", "--trace", *flags, source, error="E_LIMIT")[1]
        detail = f"needs {needed} logical bytes, {left} remaining"
        assert detail in observed and "first over budget: " + detail in plan, (observed, plan)
        assert f"main.lsyn:{site}" in observed and f"main.lsyn:{site}" in plan, (observed, plan)
        assert ("budget caller" in plan) == bool(caller), plan
        if caller:
            assert f"main.lsyn:{caller}" in observed and f"main.lsyn:{caller}" in plan, (observed, plan)
        assert (", iteration " in plan) == bool(iteration), plan
        if iteration:
            assert f", iteration {iteration}:" in plan, plan
    entry_work("var a = [1, 2]\na[0] = 4\nignore a\n", 152, False, 224)
    entry_work("var a = [1]\nignore a.remove_at(0)\n", 104)

    entry_work("function unused():\n    ignore [1, 2, 3, 4, 5]\n\n" + entry, 456)
    entry_work("function make():\n    ignore [1, 2]\n\nfor i in range(3):\n    make()\n    ignore [3]\n", 552)
    entry_work("ignore [1]\nfor i in range(0):\n    ignore [3, 4]\n", 72)
    branch = """function choose(flag: Bool):
    if flag:
        ignore [1, 2]
    else:
        ignore [3, 4, 5]
    ignore [7]

choose(true)
"""
    entry_work(branch, 184, False, 224)
    entry_work(branch.replace("choose(true)", "choose(false)"), 184, False, 224)
    entry_work(branch.replace("[3, 4, 5]", "[3, 4]"), 184)
    entry_work("val a = [1, 2]\nassert a == a\n", 112, False)
    entry_work("ignore [1]\n" * 25, 1800)
    source.write_text("function library() -> List[Int]:\n    return [1, 2]\n")
    assert "entry list work" not in run("check", "--data-cost", source)[1]

    def check_work(program, estimates, observed):
        source.write_text(program)
        assert not run("check", source)[1]
        plan = run("check", "--data-cost", source)[1]
        for estimate in estimates:
            assert "logical bytes per update: " + estimate + "\n" in plan, plan
        output = Path(work) / "prices"
        run("build", "--data-cost", source, output)
        reports = [run(mode, "--data-cost", source)[1] for mode in ("start", "start-jit")]
        reports.append(subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr)
        for report in reports:
            for row in observed:
                assert row in report, report

    opt = "--optimize-list-lengths"
    for driver in ("check", "start", "start-jit", "build"):
        assert opt in run("--help", driver)[0]
    repeated_append = lesson.with_name("list_length_optimization.lsyn").read_text()
    huge = 2**64 - 2
    source.write_text(repeated_append.replace(", 64):", f", {huge}):"))
    assert f"old slots copied {huge*(huge-1)//2}" in run("check", "--data-cost", source)[1]
    source.write_text(repeated_append)
    assert "new slot buffers: 64 | old slots copied 2016" in run("check", "--data-cost", source)[1]
    assert "new slot buffers: 7 | old slots copied 63" in run("check", opt, "--data-cost", source)[1]
    run("check", opt, opt, source, error="duplicate --optimize-list-lengths")
    assert "entry list work: 2592 logical bytes" in run("check", opt, "--data-cost", source)[1]
    for mode in ("start", "start-jit"):
        original = run(mode, "--data-cost", source)[1]
        optimized = run(mode, opt, "--data-cost", source)[1]
        assert "list work: 85280 |" in original and "list work: 2592 |" in optimized, (original, optimized)
        assert "append (reuse) | 2560 bytes | calls 64 | max 40" in optimized, optimized
        if mode == "start-jit":
            assert "new slot buffers: 64 | reserved 16640 bytes | old slots copied 16128 bytes" in original, original
            assert "new slot buffers: 7 | reserved 1016 bytes | old slots copied 504 bytes" in optimized, optimized
        run(mode, "--list-work-bytes", "2592", source, error="E_LIMIT")
        run(mode, opt, "--list-work-bytes", "2592", source)
        denied = run(mode, opt, "--list-work-bytes", "2591", source, error="E_LIMIT")[1]
        assert "main.lsyn:4:5" in denied and "needs 40 logical bytes, 39 remaining" in denied, denied
    output = Path(work) / "optimized"
    # Retaining the old list prevents reservation until length extraction.
    partial = run("check", reserve, "--data-cost", source)[1]
    assert "slots fit" not in partial
    assert "try --optimize-data: save the old length" in partial, partial
    assert run("start-jit", reserve, "--data-cost", source) == run("start-jit", "--data-cost", source)
    expected = "new slot buffers: 1 | reserved 512 bytes | old slots copied 0 bytes"
    assert expected in run("start-jit", opt, reserve, "--data-cost", source)[1]
    for budget, limit in (("--list-work-bytes", "2591"), ("--list-live-bytes", "2591"), ("--list-elements", "63")):
        baseline = run("start-jit", opt, budget, limit, source, error="E_LIMIT")
        assert baseline == run("start-jit", opt, reserve, budget, limit, source, error="E_LIMIT"), baseline
    for level in ("-O0", "-O2"):
        run("build", level, opt, reserve, "--data-cost", source, output)
        report = subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr
        assert expected in report and "list work: 2592 |" in report, report
    session = subprocess.run([cli, "build", "--session", opt, reserve, "--data-cost", source, output],
                             input="\n:quit\n", text=True, capture_output=True, check=True, timeout=30)
    assert "AOT object reused" in session.stdout, session
    report = subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr
    assert expected in report, report
    for level in ("-O0", "-O2"):
        run("build", level, opt, "--data-cost", source, output)
        report = subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr
        assert "list work: 2592 |" in report and "append (reuse)" in report, report
    session = subprocess.run([cli, "build", "--session", opt, "--data-cost", source, output],
                             input="\n:quit\n", text=True, capture_output=True, check=True, timeout=30)
    assert "AOT object reused" in session.stdout, session
    report = subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr
    assert "list work: 2592 |" in report and source.read_text() == repeated_append
    # More than one read must keep the original value even across intervening writes.
    source.write_text("""var a = [1, 2]
val old = a
a.append(3)
val mid = a
a.append(4)
assert mid.length() == 3
assert old.length() == 2
assert old.length() + mid.length() == 5
assert a[2] == 3 and a[3] == 4
""")
    for mode in ("start", "start-jit"):
        assert "list work: 192 |" in run(mode, opt, "--data-cost", source)[1]
    example = lesson.with_name("list_work_plan.lsyn").read_text()
    def check_saving(program, before, after, calls=1):
        saved = before - after
        source.write_text(program)
        plan = run("check", "--data-cost", source)[1]
        hint = f"save length() before the update: {before} -> {after} logical bytes per update, saving {saved}"
        assert plan.count(hint) == 1, plan
        fixed = program.replace("val previous = items", "val previous = items.length()").replace(
            "previous.length()", "previous")
        def measured(mode, text):
            source.write_text(text)
            return int(run(mode, "--data-cost", source)[1].split("list work: ")[1].split()[0])
        for mode in ("start", "start-jit"):
            assert measured(mode, program) - measured(mode, fixed) == saved * calls, program
            expect = measured(mode, fixed)
            source.write_text(program)
            report = run(mode, opt, "--data-cost", source)[1]
            assert f"list work: {expect} |" in report, (program, report)
            source.write_text(fixed)
        assert "saving " not in run("check", "--data-cost", source)[1]

    check_saving(example, 152, 40)
    snapshot = "var items = [1, 2, 3]\nval previous = items\n"
    read = "\nassert previous.length() == 3\nignore items\n"
    for op, before, after in (("items.append(4)", 192, 40), ("items.insert(1, 4)", 192, 104),
                              ("ignore items.remove_at(1)", 112, 64), ("items[0] = 4", 152, 40),
                              ("items = items + [4, 5]", 232, 80)):
        check_saving(snapshot + op + read, before, after)
    branches = lesson.with_name("list_length_branches.lsyn").read_text()
    check_saving(branches, 152, 40, 2)
    repeated = snapshot + "items.append(4)\nfor i in range(3):\n    assert previous.length() == 3\n"
    check_saving(repeated, 192, 40)
    for program, budget in ((branches, 304), (repeated, 192)):
        source.write_text(program)
        for level in ("-O0", "-O2"):
            run("build", level, opt, "--data-cost", "--list-work-bytes", str(budget), source, output)
            report = subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr
            assert f"list work: {budget} |" in report and "append (reuse)" in report, report
    check_saving(repeated.replace("range(3)", "range(0)"), 192, 40)
    check_saving(repeated.replace("items.append(4)", "items.insert(1, 4)"), 192, 104)
    check_saving(repeated + "assert previous.length() == 3\n", 192, 40)
    for program in (
            snapshot + "items.append(4)" + read + "ignore previous[0]\n",
            branches.replace("assert previous.length() > 0", "ignore previous[0]"),
            repeated + "ignore previous[1]\n",
            snapshot.replace("val previous", "val held = [items]\nval previous") +
                "items.append(4)" + read + "ignore held[0]\n",
            snapshot + "items = items + items" + read,
            "var items = [1]\nval previous = items\nignore items.remove_at(0)\nassert previous.length() == 1\n",
            "function make() -> List[Int]:\n    return [1, 2, 3]\nvar items = make()\nval previous = items\nitems.append(4)" + read):
        source.write_text(program)
        plan = run("check", "--data-cost", source)[1]
        assert "saving " not in plan and "save length()" not in plan, (program, plan)
        assert plan == run("check", opt, "--data-cost", source)[1], program
        for mode in ("start", "start-jit"):
            assert run(mode, opt, "--data-cost", source) == run(mode, "--data-cost", source), program

    # Different incoming lists and a consumed length cannot share one scalar.
    for program in ("""function choose(flag: Bool):
    var items = [1, 2]
    var previous = items
    items.append(3)
    if flag:
        previous = [0]
    assert (previous.length() == 1) == flag
    assert items.length() == 3

choose(true)
choose(false)
""", """function consume(take size: UInt[64]):
    assert size == 2

var items = [1, 2]
val previous = items
items.append(3)
for i in range(3):
    val size = previous.length()
    consume(take size)
    assert previous.length() == 2
assert items.length() == 3
"""):
        source.write_text(program)
        for mode in ("start", "start-jit"):
            assert run(mode, opt, "--data-cost", source) == run(mode, "--data-cost", source), program

    source.write_text(branches.replace("assert previous.length() > 0", "ignore [0][previous.length()]"))
    for mode in ("start", "start-jit"):
        error = run(mode, opt, source, error="E_INDEX")[1]
        assert "index 2, length 1" in error and "main.lsyn:8:19" in error, error
        assert "main.lsyn:6:" not in error and "<list-length>" not in error, error

    check_work(example, ["materialize 152", "in place 104 | detach 192", "in place 128 | detach 152"],
               ["append (materialize) | 152 bytes", "insert (shift) | 104 bytes",
                "remove (shift) | 128 bytes", "list work: 496"])
    check_work("var a: List[UInt[8]] = [1,2]\na.insert(0,3)\n", ["in place 99 | detach 131"],
               ["insert (shift) | 99 bytes"])
    check_work("var a = [1,2]\na.append(18446744073709551616)\n", ["reuse 48"],
               ["append (reuse) | 48 bytes"])
    check_work("var a = [1,2]\na[0] = 4\nval b = a + [3,4]\nignore b\n",
               ["reuse 40 | detach 112", "reuse 80 | detach 192"],
               ["index update (reuse) | 40 bytes", "list concat (reuse) | 80 bytes"])
    check_work("var a = [1, 2]\nval held = [a]\na.append(3)\nignore held.length()\n",
               ["reuse 40 | detach 152"], ["append (detach shared) | 152 bytes"])
    check_work('var a = ["🌱","я"]\na.insert(0,"")\n', ["in place 97 | detach 135"],
               ["insert (shift) | 97 bytes"])
    check_work("var rows = [[1,2]]\nrows.append([3,4,5])\n", ["reuse 184"],
               ["append (reuse) | 184 bytes"])
    check_work("function make() -> List[Int]:\n    return [1, 2]\nvar a = make()\na.append(3)\n",
               ["reuse 40 | detach 152"], ["append (detach nonlocal) | 152 bytes"])
    flow = lesson.with_name("list_work_flow.lsyn").read_text()
    check_work(flow, ["reuse 40 | detach 152"], ["append (detach nonlocal) | 152 bytes"])
    check_work(flow.replace("[3, 4]", "[3, 4, 5]"), ["reuse 40 | detach unknown"],
               ["append (detach nonlocal) | 152 bytes"])
    check_work("""function append_one(xs: List[Int], x: Int) -> List[Int]:
    var items = xs
    items.append(x)
    return items

var a = append_one([1, 2], 3)
a.append(4)
ignore a
""", ["reuse 40 | detach 192"], ["append (detach nonlocal) | 192 bytes"])
    check_work("""function choose(flag: Bool):
    var a = [1, 2]
    if flag:
        a = [3, 4]
    a.insert(0, 5)
    assert a.length() == 3

choose(true)
choose(false)
""", ["in place 104 | detach 152"], ["insert (shift) | 208 bytes | calls 2 | max 104"])
    # The number of shifted slots stays known even if the UTF-8 payload varies.
    check_work("""function test(flag: Bool):
    var a = ["a", "b"]
    if flag:
        a = ["я", "🌱"]
    a.insert(1, "x")
    ignore a

test(true)
test(false)
""", ["in place 65 | detach unknown"], ["insert (shift) | 130 bytes | calls 2 | max 65"])
    stable = """var a = [1, 2]
for i in range(0, 3):
    a[0] = 4
a.insert(0, 5)
assert a.length() == 3
"""
    check_work(stable, ["reuse 40 | detach 112", "in place 104 | detach 152"],
               ["insert (shift) | 104 bytes"])
    # Neither the loop body nor its successor can use the first iteration's cost.
    source.write_text(stable.replace("a[0] = 4", "a.insert(0, 4)").replace("== 3", "== 6"))
    assert "logical bytes per update" not in run("check", "--data-cost", source)[1]
    assert "insert (shift) | 200 bytes" in run("start", "--data-cost", source)[1]
    check_work("""function make(n: Int) -> List[Int]:
    if n == 0:
        return [1, 2]
    return make(n - 1)
var a = make(2)
a.append(3)
ignore a
""", ["reuse 40 | detach unknown"], ["append (detach nonlocal) | 152 bytes"])
    source.write_text("function add(x: Int):\n    var a = [1, 2]\n    a.append(x)\nadd(3)\n")
    assert "logical bytes per update" not in run("check", "--data-cost", source)[1]

    # Match the entire first error, including the denied operation and
    # exact remaining credit. No profiling flag is needed.
    def check_credit(limit, expected, flags=()):
        options = [*flags, "--list-work-bytes", str(limit)]
        reports = [run(mode, *options, source, error="E_LIMIT")[1] for mode in ("start", "start-jit")]
        app = Path(work) / "denied"
        run("build", *options, source, app)
        result = subprocess.run([app], capture_output=True, text=True, timeout=15)
        assert result.returncode == 1, result
        reports.append(result.stderr)
        for report in reports:
            errors = [line for line in report.splitlines() if line.startswith("error[")]
            assert errors == ["error[E_LIMIT]: List work budget exhausted: " + expected], report
        return reports

    source.write_text(lesson.read_text())
    for report in check_credit(392, "append (materialize) needs 392 logical bytes, 40 remaining"):
        assert report.count("previous value used here") == 1 and "main.lsyn:7:12" in report, report
    for body, limit, detail in [
        ("var a = [1, 2]\na.insert(0, 9)\nignore a", 215, "insert (shift) needs 104 logical bytes, 103 remaining"),
        ("var a = [1, 2]\nignore a.remove_at(0)", 175, "remove (shift) needs 64 logical bytes, 63 remaining"),
        ("var a = [1, 2]\na[0] = 9\nignore a", 151, "index update (reuse) needs 40 logical bytes, 39 remaining"),
        ("val a = [1, 2]\nignore a.try_slice(0, 2)", 223, "list/array slice (materialize) needs 112 logical bytes, 111 remaining"),
        ("val a = [1, 2]\nassert a == a", 335, "list equality (compare) needs 224 logical bytes, 223 remaining"),
        ('val a = ["🌱", "я"]\nignore a', 1, "list literal (materialize) needs 102 logical bytes, 1 remaining"),
        ("val a: Array[UInt[8], 4096] = array.fill(97, 4096)\nignore a", 1, "array (materialize) needs 135200 logical bytes, 1 remaining"),
        ("function make() -> List[Int]:\n    return [1, 2]\nvar a = make()\na.append(3)\nignore a",
         150, "append (detach nonlocal) needs 152 logical bytes, 38 remaining"),
    ]:
        source.write_text(body + "\n")
        check_credit(limit, detail)
    owner = "another list retains this value here"
    for statement, limit, detail in [
        ("a.append(3)", 430, "append (detach shared) needs 152 logical bytes, 142 remaining"),
        ("a.insert(1, 3)", 430, "insert (detach shared) needs 152 logical bytes, 142 remaining"),
        ("ignore a.remove_at(0)", 330, "remove (detach shared) needs 72 logical bytes, 42 remaining"),
    ]:
        source.write_text(f"var a = [1, 2]\nval b = [a]\n{statement}\nassert b[0].length() == 2\n")
        for report in [run("check", "--data-cost", source)[1], *check_credit(limit, detail)]:
            assert "previous value" not in report, report
            assert report.count(owner) == 1 and "main.lsyn:2:9" in report, report

    # Compare predictions with the independent runtime reference count.
    for initial, update, keep, operation in product(
            ("[a]", "[[9]]"),
            ("", "b.append(a)", "b.append([9])", "b.insert(0, a)", "b[0] = [9]", "b[0] = a"),
            (True, False),
            ("a.append(3)", "a.insert(0, 3)", "ignore a.remove_at(1)", "a[0] = 4")):
        read = "assert b.length() > 0"
        steps = [operation, read] if keep else [read, operation]
        source.write_text("\n".join(["var a = [1, 2]", "var b = " + initial, update, *steps, "ignore a", ""]))
        plan = run("check", "--data-cost", source)[1]
        observed = run("start", "--data-cost", source)[1]
        assert (owner in plan) == ("(detach shared)" in observed), (source.read_text(), plan, observed)

    def ownership_report(report):
        # A peak can refer to the same update as the ownership diagnostic.
        return report.partition("  entry peak live")[0]

    # Both the holder and its child must survive the join with the same origin.
    captured = lesson.with_name("data_cost_owner.lsyn").read_text()
    shared = "append (detach shared) needs 152 logical bytes, 142 remaining"
    for flag in ("true", "false"):
        source.write_text(captured.replace("change(true)", f"change({flag})"))
        for report in [run("check", "--data-cost", source)[1], *check_credit(430, shared)]:
            for marker in (owner, "returned list retains the argument here", ":9:5", ":6:13", ":2:12"):
                assert ownership_report(report).count(marker) == 1, report

    divergent = captured.replace("val b = keep(a)", "var b = [a]").replace(
        "assert b.length() == 1", "b = [[9]]").replace("b[0].length() == 2", "b.length() == 1")
    possible = "possible list sharing depends on this condition"
    yes = "if true, another list may retain this value here"
    no = "if false, another list may retain this value here"
    source.write_text(divergent)
    plan = run("check", "--data-cost", source)[1]
    assert no in plan and yes not in plan and "possible detach" in plan, plan
    for report in check_credit(535, "append (reuse) needs 40 logical bytes, 39 remaining"):
        assert owner not in report and possible not in report and no not in report, report
    source.write_text(divergent.replace("change(true)", "change(false)"))
    for report in check_credit(430, shared):
        assert no in report and possible in report and owner not in report, report

    conditional = lesson.with_name("data_cost_condition.lsyn").read_text()
    source.write_text(conditional)
    denied = "append (detach shared) needs 152 logical bytes, 40 remaining"
    for report in [run("check", "--data-cost", source)[1], *check_credit(472, denied)]:
        for marker in (possible, yes, ":5:5", ":6:19", ":9:5"):
            assert ownership_report(report).count(marker) == 1, report
        assert no not in report and owner not in report, report
    source.write_text(conditional.replace("change(true)", "change(false)"))
    for mode in ("start", "start-jit"):
        run(mode, "--list-work-bytes", "472", source)
    for report in check_credit(471, "append (reuse) needs 40 logical bytes, 39 remaining"):
        assert possible not in report and yes not in report, report

    # A different capture on each arm still guarantees sharing. The static
    # explanation must leave both possibilities open in the built program.
    source.write_text(conditional.replace("history = [other]", "history = [items]"))
    for report in [run("check", "--data-cost", source)[1], *check_credit(472, denied)]:
        assert "both branches retain" in report and "possible detach" not in report, report
        assert yes in report and no in report and ":6:19" in report and ":8:19" in report, report

    # An owner that survives both paths is a stronger explanation.
    source.write_text(conditional.replace("    val other", "    val prior = [items]\n    val other")
                      .replace("    assert history", "    assert prior.length() == 1\n    assert history"))
    for report in [run("check", "--data-cost", source)[1], *check_credit(648, denied)]:
        assert owner in report and ":3:17" in report and possible not in report, report

    # A returned literal of the same type need not contain the input.
    source.write_text(captured.replace("return [items]", "return [[9]]"))
    for report in [run("check", "--data-cost", source)[1],
                   *check_credit(359, "append (reuse) needs 40 logical bytes, 39 remaining")]:
        assert owner not in report and "returned list retains" not in report, report
    source.write_text(divergent.replace("if flag:", "for i in range(0, 2):"))
    plan = run("check", "--data-cost", source)[1]
    assert owner not in plan and possible not in plan, plan

    # Parameter order and edge arguments must agree, even for identical types.
    for returned, swap, change, flag in product(
            ("first", "second"), (True, False),
            ("assert b.length() == 1", "b = [[9]]", "a = [3, 4]", "b.append([9])"), ("true", "false")):
        source.write_text(f"""function keep(borrow first: List[Int], borrow second: List[Int]) -> List[List[Int]]:
    return [{returned}]

function change(flag: Bool):
    var a = [1, 2]
    val other = [4, 5]
    var b = keep({'other, a' if swap else 'a, other'})
    if flag:
        {change}
    a.append(3)
    assert b.length() > 0

change({flag})
""")
        plan = run("check", "--data-cost", source)[1]
        observed = run("start", "--data-cost", source)[1]
        captured_a = (returned == "second") == swap
        replaced = change.startswith(("a =", "b ="))
        assert (owner in plan) == (captured_a and not replaced), (source.read_text(), plan)
        assert (no in plan) == (captured_a and replaced) and yes not in plan, (source.read_text(), plan)
        if captured_a and replaced:
            assert "if false, this call may retain the argument" in plan, plan
        assert ("(detach shared)" in observed) == (captured_a and not (replaced and flag == "true")), observed

    # Drop the more recent holder, leaving the first one live.
    source.write_text("var a = [1, 2]\nval b = [a]\nval c = [a]\nassert c.length() == 1\n"
                      "a.append(3)\nassert b.length() == 1\n")
    updates, boundary, peak = run("check", "--data-cost", source)[1].partition("  entry peak live")
    assert "  entry list work:" in updates, updates
    # c raises the earlier peak, but only b still holds a at append.
    assert boundary and "main.lsyn:3:9" in peak and "main.lsyn:6:8" in peak, peak
    totals = "List 416, Text/Bytes 0, Int 48"
    for mode in ("start", "start-jit"):
        assert totals in peak and totals in run(mode, "--data-cost", source)[1], peak
    for report in [updates,
                   *check_credit(610, "append (detach shared) needs 152 logical bytes, 146 remaining")]:
        assert "main.lsyn:2:9" in report and "main.lsyn:3:9" not in report and owner in report, report

    source.write_text("var a = [1, 2]\nvar b: List[List[Int]] = []\nb.append(a)\n"
                      "a.append(3)\nassert b.length() == 1\n")
    for report in [run("check", "--data-cost", source)[1],
                   *check_credit(430, "append (detach shared) needs 152 logical bytes, 142 remaining")]:
        assert owner in report and "main.lsyn:3:1" in report, report

    source.write_text("var a = [1, 2]\nvar b = [a]\nb.append([9])\n"
                      "a.append(3)\nassert b.length() == 2\n")
    for report in [run("check", "--data-cost", source)[1],
                   *check_credit(610, "append (detach shared) needs 152 logical bytes, 146 remaining")]:
        assert owner in report and "main.lsyn:2:9" in report, report

    # Released or overwritten containers no longer force a detach.
    for body, limit in [("val b = [a]\nassert b.length() == 1", 327),
                        ("var b = [a]\nb[0] = [9]", 503)]:
        source.write_text(f"var a = [1, 2]\n{body}\na.append(3)\nignore a\n")
        for report in [run("check", "--data-cost", source)[1],
                       *check_credit(limit, "append (reuse) needs 40 logical bytes, 39 remaining")]:
            assert owner not in report, report

    source.write_text("function make() -> List[Int]:\n    return [1, 2]\nvar a = make()\n"
                      "val b = [a]\na.append(3)\nassert b.length() == 1\n")
    for report in check_credit(430, "append (detach nonlocal) needs 152 logical bytes, 142 remaining"):
        assert owner not in report, report
    # Distinguish the caller of the second, more expensive update. Direct
    # candidates belong in the plan, while runtime errors need the actual call.
    parameters = lesson.with_name("data_cost_parameter.lsyn").read_text()
    indirect = parameters.replace("var small", "val apply: (Int, inout List[Int]) -> Unit effects [mutate] = add\nvar small")
    indirect = indirect.replace("\nadd(", "\napply(")
    denied_parameter = "append (detach nonlocal) needs 232 logical bytes, 24 remaining"
    forwarded = lesson.with_name("data_cost_forward.lsyn").read_text()
    source.write_text(forwarded)
    plan = run("check", "--data-cost", source)[1]
    assert plan.count("possible caller") == 4, plan
    for arg, param, line in [(2, 1, 5), (1, 2, 8)]:
        label = f"possible caller (argument {arg}), forwarded from parameter {param}:"
        assert any(label in row and row.endswith(f"main.lsyn:{line}:5") for row in plan.splitlines()), plan
    assert "main.lsyn:12:1" in plan and "main.lsyn:13:1" in plan, plan
    for report in check_credit(400, denied_parameter, ["--trace"]):
        assert all(f"main.lsyn:{pos}" in report for pos in ("2:5", "5:5", "8:5", "13:1")), report
        assert "main.lsyn:12:1" not in report, report

    # A local replacement breaks the chain even when a list parameter exists.
    replaced = forwarded.replace("    add(value, inout xs)",
                                 "    var local = [value]\n    add(value, inout local)\n    xs = local")
    replaced = replaced.replace("large.length() == 5", "large.length() == 2")
    source.write_text(replaced)
    plan = run("check", "--data-cost", source)[1]
    assert plan.count("possible caller") == 1 and "forwarded from" not in plan, plan

    for report in check_credit(400, "append (detach nonlocal) needs 112 logical bytes, 64 remaining"):
        assert report.count("argument passed here") == 1 and "main.lsyn:6:5" in report, report
        assert "main.lsyn:14:1" not in report, report

    # A deep first call displaces every saved site. When it returns the
    # second argument must still resolve to the outermost call.
    chain = parameters.split("var small")[0]
    for i in range(8):
        callee = f"step{i-1}" if i else "add"
        chain += f"function step{i}(n: Int, inout xs: List[Int]):\n    {callee}(n, inout xs)\n\n"
    chain += """function both(inout a: List[Int], inout b: List[Int]):
    step7(2, inout a)
    add(5, inout b)

var small = [1]
var large = [1, 2, 3, 4]
both(inout small, inout large)
assert small.length() == 2
assert large.length() == 5
"""
    source.write_text(chain)
    outer = chain.splitlines().index("both(inout small, inout large)") + 1
    for limit, error in [(300, "append (detach nonlocal) needs 112 logical bytes, 36 remaining"),
                         (400, denied_parameter)]:
        for report in check_credit(limit, error):
            column = 12 if limit == 300 else 25
            assert report.count("argument passed here") == 1 and f"main.lsyn:{outer}:{column}" in report, report

    # Source order is reversed. Only underline the list passed to the denied append.
    named = lesson.with_name("data_cost_arguments.lsyn").read_text()
    indirect_lists = named.replace("both(b = inout large, a = inout small)",
        "val apply: (inout List[Int], inout List[Int]) -> Unit effects [mutate] = both\n"
        "apply(inout small, inout large)")
    for program, line, small, large in [(named, 10, 33, 16), (indirect_lists, 11, 13, 26)]:
        source.write_text(program)
        if program == named:
            plan = run("check", "--data-cost", source)[1]
            assert all(f"main.lsyn:{line}:{col}" in plan for col in (small, large)), plan
        for limit, error, col in [(300, "append (detach nonlocal) needs 112 logical bytes, 36 remaining", small),
                                  (400, denied_parameter, large)]:
            for report in check_credit(limit, error):
                location = report.split("argument passed here: ", 1)[1].splitlines()
                assert location[0].endswith(f"main.lsyn:{line}:{col}"), report
                if len(location) > 2:
                    assert location[2].strip() == "|"+(" " * col)+"^^^^^", report
        for flags in (["--trace"], ["--data-cost"], ["--data-cost", "--trace", "--steps", "10000"]):
            for report in check_credit(400, denied_parameter, flags):
                assert report.count("argument passed here:") == 1, report
                assert report.split("argument passed here: ")[1].splitlines()[0].endswith(f"main.lsyn:{line}:{large}"), report
                calls = [row for row in report.splitlines() if "called from:" in row]
                assert len(calls) == 2 and calls[0].endswith("main.lsyn:6:5"), report
                assert calls[1].endswith(f"main.lsyn:{line}:1"), report
                if "--data-cost" in flags:
                    assert "Data cost (partial)" in report and "list work: 376 " in report, report
                    assert f"main.lsyn:{line}:{small}" in report and "232 bytes | calls" not in report, report

    # An inner two-list call must not leak its argument into a trace
    # when the actual source is a single-list call further out.
    source.write_text(named.split("var small")[0] + """function wrapper(inout x: List[Int]):
    var local = [1]
    both(inout local, inout x)

var large = [1, 2, 3, 4]
wrapper(inout large)
assert large.length() == 5
""")
    for report in check_credit(400, denied_parameter, ["--data-cost"]):
        assert "argument passed here" not in report and report.count("called from:") == 3, report
        assert "main.lsyn:13:1" in report, report

    indirect_relay = forwarded.replace("    add(value, inout xs)",
        "    val apply: (Int, inout List[Int]) -> Unit effects [mutate] = add\n    apply(value, inout xs)")
    for program, line in [(parameters, 7), (indirect, 8), (forwarded, 13), (indirect_relay, 14)]:
        source.write_text(program)
        plan = run("check", "--data-cost", source)[1]
        assert "argument 2" in plan, plan
        if program == parameters:
            assert plan.count("possible caller (argument 2)") == 2, plan
        for flags in ([], ["--trace"]):
            for report in check_credit(400, denied_parameter, flags):
                assert "argument 2" in report and "main.lsyn:2:5" in report, report
                assert report.count(f"main.lsyn:{line}:1") == 1 and f"main.lsyn:{line-1}:1" not in report, report
                assert ("argument passed here" in report) == (not flags), report
                assert ("called from:" in report) == bool(flags), report

    # A worker's inner call must survive both the task join and the unwind
    # of the surrounding function.
    source.write_text("""function change(inout items: List[Int]):
    items.append(3)

function sum(n: Int) -> UInt[64]:
    var a = [n]
    change(inout a)
    return a.length()

function fork() -> UInt[64]:
    effects [suspend]
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => sum(2))
        val last = group.spawn(() => sum(3))
        (group.join(first), group.join(last))
    return a + b

assert fork() == 4
""")
    for report in check_credit(180, "append (detach nonlocal) needs 112 logical bytes, 18 remaining"):
        assert report.count("argument passed here") == 1 and "main.lsyn:6:5" in report, report
        assert "main.lsyn:17:" not in report, report

    received = "list received from this call"
    returned = "value returned here"
    modes = lesson.with_name("data_cost_modes.lsyn").read_text()
    source.write_text(modes)
    plan = run("check", "--data-cost", source)[1]
    assert received in plan and "possible nonlocal input" in plan and possible in plan, plan
    for report in check_credit(584, "append (detach nonlocal) needs 152 logical bytes, 40 remaining"):
        assert possible not in report and yes not in report, report
        for marker in (received, returned, ":7:17", ":2:5", ":14:5"):
            assert report.count(marker) == 1, report
    source.write_text(modes.replace("change(true, true)", "change(false, true)"))
    for report in check_credit(472, "append (detach shared) needs 152 logical bytes, 40 remaining"):
        assert possible in report and yes in report and received not in report and returned not in report, report

    outside = "append (detach nonlocal) needs 152 logical bytes, 38 remaining"
    for body, label, position in [
        ("function change(inout items: List[Int]):\n    items.append(3)\nvar a = [1, 2]\nchange(inout a)",
         "list received as a parameter", ":1:1"),
        ("val pair = ([1, 2], 9)\nval (items, n) = pair\nvar a = items\na.append(3)\nignore n",
         "list obtained here", ":2:6"),
        ("function make() -> List[Int]:\n    return [1, 2]\n\nvar a = make()\nfor i in range(0, 3):\n    a.append(3)",
         received, ":4:9"),
    ]:
        source.write_text(body + "\n")
        for report in [run("check", "--data-cost", source)[1], *check_credit(150, outside)]:
            assert label in report and position in report, report

    # Distinct calls must not inherit the first source encountered at a join.
    source.write_text("""function make() -> List[Int]:
    return [1, 2]

function change(flag: Bool):
    var a = make()
    if flag:
        a = make()
    a.append(3)
    assert a.length() == 3

change(false)
""")
    for report in [run("check", "--data-cost", source)[1], *check_credit(150, outside)]:
        assert received not in report and returned not in report, report

    source.write_text('ignore stdout.write_line("once")\nvar a = [1]\na.append(2)\nassert a.length() == 2\n')
    out, totals = run("start-jit", "--data-cost", source)
    assert out == "once\n" and totals.count("JIT totals") == 1, (out, totals)
    out, partial = run("start-jit", "--data-cost", "--list-work-bytes", "72", source, error="E_LIMIT")
    assert out == "once\n" and "list work: 72" in partial and "main.lsyn:3:" in partial, (out, partial)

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
    plan = run("check", "--data-cost", source)[1]
    assert "detach: another list" in plan and "main.lsyn:3:18" in plan, plan
    assert "append (detach shared)" in run("start", "--data-cost", source)[1]
    detached = run("start-jit", "--data-cost", source)[1]
    assert "append (detach shared) | 152 bytes" in detached, detached
    assert "new slot buffers: 1 | reserved 24 bytes | old slots copied 16 bytes" in detached, detached

    # Equal buffer sizes do not imply reuse when the header changed.
    source.write_text("""function aliases():
    var a = [1, 2]
    a.append(3)
    val nested = [a]
    a.append(4)
    assert nested[0] == [1, 2, 3]
aliases()
""")
    detached = run("start-jit", "--data-cost", source)[1]
    assert "new slot buffers: 1 | reserved 32 bytes | old slots copied 24 bytes" in detached, detached

    source.write_text("""function spare():
    var items: List[UInt[8]] = [1, 2]
    items.append(3)
    items.append(4)
    assert items.length() == 4
spare()
""")
    spare = run("start-jit", "--data-cost", source)[1]
    assert "new slot buffers: 1 | reserved 4 bytes | old slots copied 2 bytes" in spare, spare
    assert "new slot buffers: 0 | reserved 0 bytes | old slots copied 0 bytes" in spare, spare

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
    jit_out, jit_costs = run("start-jit", "--data-cost", source)
    assert jit_out == out and logical_rows(jit_costs) == costs.splitlines()[1:], jit_costs
    for row in ("Text concat (output) | 72 bytes | calls 8 | max 16",
                "Bytes concat (output) | 36 bytes", "Text join (output) | 7 bytes",
                "Text slice (output) | 4 bytes", "Bytes slice (output) | 4 bytes"):
        assert row in costs, costs
    for copied in (72, 36, 7, 4):
        assert f"payload copied: {copied} bytes | shared 0 bytes" in jit_costs, jit_costs

    source.write_text("""function probe():
    var text = "я"
    var data = b"ab"
    for i in range(16):
        text = text + text
        data = data + data
    val part = text[4096:]
    ignore part[4096:]
    ignore data.try_slice(8192, 131072)
    ignore data[::2]
    ignore data[0:65535]
    ignore "я"[:]
    ignore data.try_slice(0, 131073)
probe()
""")
    shared = run("start-jit", "--data-cost", source)[1]
    assert shared.count("payload copied: 0 bytes | shared 122880 bytes") == 2, shared
    assert "payload copied: 114688 bytes | shared 0 bytes" in shared, shared
    assert "payload copied: 65536 bytes | shared 0 bytes" in shared, shared
    assert "payload copied: 65535 bytes | shared 0 bytes" in shared, shared
    assert "payload copied: 0 bytes | shared 2 bytes" in shared, shared
    assert "131073" not in shared, shared
    assert logical_rows(shared) == run("start", "--data-cost", source)[1].splitlines()[1:], shared
    app = Path(work) / "shared"
    run("build", "--data-cost", source, app)
    standalone = subprocess.run([app], capture_output=True, text=True, check=True, timeout=15)
    assert standalone.stderr.splitlines() == [line.replace("JIT totals", "AOT totals")
        for line in shared.splitlines() if not line.startswith("   |")], standalone.stderr

    source.write_text("""function probe(data: Bytes, start: Int):
    ignore data[start:]
probe(b"abc", 0)
probe(b"abcd", 1)
""")
    mixed = run("start-jit", "--data-cost", source)[1]
    assert "payload copied: 3 bytes | shared 3 bytes | max capacity " in mixed, mixed
    for value, pos, size in [('"я🌱"', "3", "2 Unicode scalars"), ('b"abc"', "5", "3"),
                             ("[1, 2]", "-1", "2"), ("[1]", "18446744073709551616", "1"),
                             ("array.fill(1, 4)", str(-(1 << 127)), "4"), ("[1]", str(1 << 130), "1")]:
        source.write_text(f"function at(pos: Int):\n    val data = {value}\n    ignore data[pos]\nat({pos})\n")
        expected = pos if int(pos).bit_length() <= 128 else "<more than 128 bits>"
        detail = f"index {expected}, length {size}"
        for opts in ([], ["--trace"], ["--data-cost"]):
            err = run("start", *opts, source, error="E_INDEX")[1]
            assert detail in err and err.count(detail) == 1 and "main.lsyn:3:" in err, err
            jit = run("start-jit", *opts, source, error="E_INDEX")[1]
            run("build", *opts, source, app)
            aot = subprocess.run([app], capture_output=True, text=True, timeout=15)
            assert aot.returncode == 1, aot
            def first_error(report):
                return next(line for line in report.splitlines() if line.startswith("error[E_INDEX]"))
            assert detail in first_error(err) and first_error(jit) == first_error(aot.stderr) == first_error(err), (err,jit,aot)
            for report in (err, jit, aot.stderr):
                assert report.count(detail) == 1 and "main.lsyn:3:" in report, report
                assert report.count("index passed here:") == 1 and "main.lsyn:4:4" in report, report

    # The standalone process host supplies the hook. An object for an
    # external caller must still link without the launcher.
    upper = str((1 << 128) - 1)
    source.write_text(f"function at(i: UInt[128]):\n    val a = [1]\n    ignore a[i]\nat({upper})\n")
    obj = Path(work) / "raw.o"
    run("emit-process", source, obj)
    assert b"syntrel_process_failure" not in obj.read_bytes()
    session = subprocess.run([cli, "build", "--session", source, app], input="\n:quit\n",
                             text=True, capture_output=True, timeout=15, check=True)
    assert "AOT object reused" in session.stdout + session.stderr, session
    bad = subprocess.run([app], capture_output=True, text=True, timeout=15)
    assert bad.returncode == 1 and f"index {upper}, length 1" in bad.stderr, bad

    source.write_text('var a = [1]\n' + 'a.append(1)\n' * 24)
    assert "showing 20 of 24 sites" in run("check", "--data-cost", source)[1]
    assert "showing 10 of 25 sites" in run("start", "--data-cost", source)[1]
    assert "showing 10 of 25 sites" in run("start-jit", "--data-cost", source)[1]

    branch = lesson.with_name("data_cost_branch.lsyn")
    source.write_text(branch.read_text())
    denied = "append (materialize) needs 152 logical bytes, 40 remaining"
    for report in [run("check", "--data-cost", branch)[1], *check_credit(152, denied),
                   *check_credit(152, denied, ("--trace", "--steps", "10000"))]:
        for marker in (":7:5", ":9:16", ":2:12", "previous value may be used here",
                       "parameter used here", "save length()"):
            assert ownership_report(report).count(marker) == 1, report
    run("start", branch)
    source.write_text(branch.read_text().replace("change(true)", "change(false)"))
    run("start", source)
    for report in check_credit(152, denied):
        assert "previous value may be used here" in report, report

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

    calls = lesson.with_name("data_cost_calls.lsyn")
    assert run("start", calls) == ("", "")
    report = run("start", "--data-cost", calls)[1]
    assert "list work: 624" in report and report.count("inside: <std.list>") == 4, report
    for charge, pos in (("480 bytes | calls 12", "4:13"), ("80 bytes | calls 2", "3:13")):
        row = report.split("append (reuse) | " + charge)[1].split("inside:")[0]
        assert "data_cost_calls.lsyn:" + pos in row, report
    err = run("start", "--list-work-bytes", "224", calls, error="E_LIMIT")[1]
    assert "here: <std.list>" in err and "data_cost_calls.lsyn:4:13" in err and "val small" not in err, err
    partial = run("start", "--data-cost", "--list-work-bytes", "224", calls, error="E_LIMIT")[1]
    assert partial.count("append (reuse) | 80 bytes | calls 2") == 2 and "list work: 224" in partial, partial

    source.write_text("""from std import list

function count(n: Int) -> UInt[64]:
    val inner = list.collect(range(0, n))
    return inner.length()

val outer = list.map([2, 3], count)
assert outer[0] == 2 and outer[1] == 3
""")
    report = run("start", "--data-cost", source)[1]
    nested = run("start-jit", "--data-cost", source)[1]
    assert logical_rows(nested) == report.splitlines()[1:], nested
    for charge, line in ((200, "val inner"), (80, "val outer")):
        row = report.split(f"append (reuse) | {charge} bytes")[1].split("inside:")[0]
        assert line in row, report

    source.write_text("""from std import text

val first = text.join(["a", "b"], "-")
val second = text.join(["я", "bb"], ".")
assert first == "a-b" and second == "я.bb"
""")
    report = run("start", "--data-cost", source)[1]
    assert report.count("inside: <std.text>") == 2, report
    for size, line in ((5, "val second"), (3, "val first")):
        row = report.split(f"Text join (output) | {size} bytes")[1].split("inside:")[0]
        assert line in row, report

    # rolling_min delegates to rolling_best_with, which updates two different arrays.
    source.write_text("""from std import list

val window = list.rolling_min(range(0, 7), 3)
assert window.length() == 5
""")
    report = run("start", "--data-cost", source)[1]
    assert report.count("index update (reuse)") == 2 and "at: <std." not in report, report
    err = run("start", "--list-work-bytes", "256", source, error="E_LIMIT")[1]
    assert err.count("called from:") == 1 and "val window" in err, err
    trace = run("start", "--trace", "--list-work-bytes", "256", source, error="E_LIMIT")[1]
    assert "rolling_best_with" in trace and trace.count("val window") == 1, trace

    loop = lesson.with_name("data_cost_loop.lsyn")
    warning = "possible quadratic work"
    assert run("check", loop)[1] == ""
    plan = run("check", "--data-cost", loop)[1]
    assert plan.count(warning) == 1 and "join once" in plan and "data_cost_loop.lsyn:5:" in plan, plan
    assert "range payload copied: 4160 bytes | 64 iterations | last output 128 bytes" in plan, plan
    assert "    payload copied: 128 bytes\n" in plan, plan
    assert "--blob-bytes" in run("--help", "check")[0]
    run("check", "--blob-bytes", "63", loop, error="requires --data-cost")
    limited = run("check", "--blob-bytes", "63", "--data-cost", loop)[1]
    assert "exceeds --blob-bytes if reached: iteration 32 | needs 64 bytes, limit 63" in limited, limited
    assert "exceeds --blob-bytes" not in run("check", "--data-cost", "--blob-bytes", "128", loop)[1]
    for mode in ("start", "start-jit"):
        error = run(mode, "--blob-bytes", "63", loop, error="E_LIMIT")[1]
        assert "data_cost_loop.lsyn:5:21" in error, error
        assert "(needs 64 bytes, --blob-bytes limit 63)" in error, error

    # Byte limits count UTF-8 bytes. Compare source and size across all
    # hosted paths, including task teardown and early join termination.
    def denied_bytes(program, limit, required, line, flags=()):
        source.write_text(program)
        options = [*flags, "--blob-bytes", str(limit), source]
        messages = [run(mode, *options, error="E_LIMIT")[1] for mode in ("start", "start-jit")]
        binary = Path(work) / "denied-bytes"
        run("build", *options, binary)
        result = subprocess.run([binary], text=True, capture_output=True, timeout=15)
        assert result.returncode and "E_LIMIT" in result.stderr, result
        for message in [*messages, result.stderr]:
            assert f"main.lsyn:{line}:" in message, message
            assert f"(needs {required} bytes, --blob-bytes limit {limit})" in message, message

    for literal in ('"я"', 'b"ab"'):
        program = f'var a = {literal}\nfor i in range(2):\n    a = a + {literal}\nassert a.byte_length() == 6\n'
        denied_bytes(program, 5, "6", 3, ("--optimize-data",))
        for mode in ("start", "start-jit"):
            run(mode, "--blob-bytes", "6", source)
    denied_bytes('val parts = ["я", "ab", "c"]\nval text = "-".join(parts)\n', 4, "at least 5", 2)
    denied_bytes('val parts = [b"a", b"b"]\nval x = b"--".join(parts)\n', 2, "at least 3", 2)
    denied_bytes('val parts = ["a", "я"]\nval text = "-".join(parts)\n', 3, "4", 2)
    denied_bytes("""function count(x: Text) -> UInt[64]:
    return (x + x).byte_length()

function fork() -> UInt[64]:
    effects [suspend]
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => count("я"))
        val last = group.spawn(() => count("abc"))
        (group.join(first), group.join(last))
    return a + b

assert fork() == 10
""", 3, "4", 2)

    def denied_live(program, cap, needed, charged, reason, line, effective=None):
        source.write_text(program)
        options = ["--optimize-data", "--blob-live-bytes", str(cap), source]
        messages = [run(mode, *options, error="E_LIMIT")[1] for mode in ("start", "start-jit")]
        binary = Path(work) / "denied-live"
        run("build", *options, binary)
        result = subprocess.run([binary], text=True, capture_output=True, timeout=15)
        assert result.returncode and "E_LIMIT" in result.stderr, result
        limit = cap if effective is None else effective
        unit = "byte" if needed == 1 else "bytes"
        detail = (f"needs {needed} logical {unit}, {charged} charged, {limit-charged} remaining, "
                  f"effective --blob-live-bytes limit {limit}")
        for msg in [*messages, result.stderr]:
            assert f"main.lsyn:{line}:" in msg and detail in msg and reason in msg, msg

    # The worker above receives only a share of the remaining budget.
    concat = "Both operands stay live"
    denied_live(source.read_text(), 10, 4, 2, concat, 2, effective=3)
    for literal in ('"я"', 'b"ab"'):
        denied_live(f'var a = {literal}\nfor i in range(2):\n    a = a + {literal}\nassert a.byte_length() == 6\n',
                    11, 6, 6, concat, 3)
        for mode in ("start", "start-jit"):
            run(mode, "--optimize-data", "--blob-live-bytes", "12", source)
    denied_live('val parts = ["x","яя"]\nval text = "-".join(parts)\nassert text.byte_length()==6\n',
                11, 6, 6, "parts stay live", 2)
    denied_live('val parts = [b"a",b"b"]\nval text = b"--".join(parts)\nassert text.byte_length()==4\n',
                7, 4, 4, "parts stay live", 2)
    denied_live('val a = "я"\nval v = [a,a]\nassert v[0] == a\n', 5, 4, 2, "List elements count", 2)
    denied_live('val a = ""\nval x = a + a\nassert x == a\n', 1, 1, 1, concat, 2)

    live = lesson.with_name("live_data.lsyn")
    for flag in ("--list-live-bytes", "--bigint-live-bytes", "--blob-live-bytes"):
        run("check", flag, "1", live, error="requires --data-cost")
        assert flag in run("--help", "check")[0]
    plan = run("check", "--data-cost", "--list-live-bytes", "160", "--bigint-live-bytes", "40", live)[1]
    assert "entry peak live if completed: List 160, Text/Bytes 0, Int 40 logical bytes" in plan, plan
    for flag, cap, amount, current, at in (
            ("--list-live-bytes", 159, 96, 64, "3:1"),
            ("--bigint-live-bytes", 31, 16, 16, "3:1"),
            ("--bigint-live-bytes", 39, 8, 32, "4:16")):
        denied = run("check", "--data-cost", flag, str(cap), live)[1]
        assert f"exceeds {flag} if reached: needs {amount} logical bytes, {current} charged" in denied, denied
        assert f"live_data.lsyn:{at}" in denied.splitlines()[1], denied
    assert "Int still live (16 logical bytes), next read" in denied and "live_data.lsyn:5:8" in denied, denied

    held = lesson.with_name("live_reads.lsyn")
    denied = run("check", "--data-cost", "--blob-live-bytes", "13", held)[1]
    assert "needs 4 logical bytes, 10 charged, 3 remaining" in denied, denied
    assert "Text/Bytes still live (8 logical bytes), next read" in denied and "live_reads.lsyn:4:8" in denied, denied
    before, part, join, read, last = held.read_text().splitlines()
    for lines, peak in (([before, part, join, read, last], 14), ([before, read, part, join, last], 8)):
        source.write_text("\n".join(lines)+"\n")
        plan = run("check", "--data-cost", "--blob-live-bytes", str(peak), source)[1]
        assert ("still live" in plan) == (peak == 14), plan
        for mode in ("start", "start-jit"):
            actual = run(mode, "--data-cost", source)[1]
            assert f"List 0, Text/Bytes {peak}, Int 0" in actual and f"Text/Bytes {peak}" in plan, (actual, plan)
    source.write_text("val a = 1\nval b = a << 70\nassert b > a\n")
    partial = run("check", "--data-cost", "--bigint-live-bytes", "31", source)[1]
    assert "live estimate stops here" in partial and "entry peak live if completed" not in partial, partial

    def check_live(program, flag, cap, needed, charged, at, effective=None, previous=False):
        options = [flag, str(cap), program]
        messages = [run(mode, *options, error="E_LIMIT")[1] for mode in ("start", "start-jit")]
        app = Path(work) / "denied-live-data"
        run("build", *options, app)
        result = subprocess.run([app], text=True, capture_output=True, timeout=15)
        assert result.returncode and "E_LIMIT" in result.stderr, result
        limit = effective if effective is not None else cap
        for message in [*messages, result.stderr]:
            assert (f"needs {needed} logical bytes, {charged} charged, {limit-charged} remaining, "
                    f"effective {flag} limit {limit}") in message, message
            if at:
                assert f"{program.name}:{at}" in message, message
            assert ("previous value used here" in message) == previous, message
            if previous:
                assert "live_data.lsyn:4:16" in message, message
        return messages

    integers = "--bigint-live-bytes"
    lists = "--list-live-bytes"
    check_live(live, lists, 159, 96, 64, "3:1", previous=True)
    for message in check_live(live, integers, 31, 16, 16, "3:1", previous=True):
        assert "List elements count toward the Int budget" in message, message
    check_live(live, integers, 39, 8, 32, "4:16")
    for mode in ("start", "start-jit"):
        assert "peak live: List 160, Text/Bytes 0, Int 40" in run(
            mode, "--data-cost", lists, "160", integers, "40", live)[1]
        run(mode, integers, "0", live, error="E_ARGUMENT")
    source.write_text("val a = 1\nval b = a << 70\nassert b > a\n")
    check_live(source, integers, 31, 16, 16, "2:11")
    check_live(source, integers, 7, 8, 0, "1:9")
    source.write_text("""function double(n: Int) -> Int:
    return n + n

function fork() -> Int:
    effects [suspend]
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => double(2))
        val last = group.spawn(() => double(3))
        (group.join(first), group.join(last))
    return a + b

assert fork() == 10
""")
    # Failure while copying a parameter precedes entry into the worker body.
    check_live(source, integers, 24, 8, 0, None, effective=4)
    check_live(source, integers, 40, 8, 8, "2:14", effective=12)

    huge = 2**64 - 2
    source.write_text(loop.read_text().replace("range(64)", f"range({huge})"))
    assert f"range payload copied: {huge*(huge+1)} bytes" in run("check", "--data-cost", source)[1]

    packet = lesson.with_name("bytes_range_cost.lsyn")
    plan = run("check", "--data-cost", packet)[1]
    assert "range payload copied: 24 bytes | 4 iterations | last output 9 bytes" in plan, plan
    assert "    payload copied: 17 bytes\n" in plan, plan
    limited = run("check", "--data-cost", "--blob-bytes", "16", packet)[1]
    assert "exceeds --blob-bytes if reached: needs 17 bytes, limit 16" in limited, limited
    output = Path(work) / "packet"
    run("build", "--data-cost", packet, output)
    for report in (run("start-jit", "--data-cost", packet)[1],
                   subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr):
        assert "payload copied: 24 bytes | shared 0 bytes" in report, report
        assert "payload copied: 17 bytes | shared 0 bytes" in report, report
    reserve_blob = "--reserve-blob-growth"
    for driver in ("check", "start-jit", "build"):
        assert reserve_blob in run("--help", driver)[0]
    run("check", reserve_blob, loop, error="requires --data-cost")
    run("start-jit", reserve_blob, reserve_blob, loop, error="duplicate --reserve-blob-growth")
    for example, copied, shared in ((loop, 128, 4032), (packet, 9, 15)):
        plan = run("check", reserve_blob, "--data-cost", example)[1]
        assert f"with exclusive reserve: {copied} bytes copied" in plan, plan
        expected = f"payload copied: {copied} bytes | shared {shared} bytes"
        assert expected in run("start-jit", reserve_blob, "--data-cost", example)[1]
        for level in ("-O0", "-O2"):
            run("build", level, reserve_blob, "--data-cost", example, output)
            report = subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr
            assert expected in report, report
    session = subprocess.run([cli, "build", "--session", reserve_blob, "--reserve-list-growth", "--data-cost", loop, output],
                             input="\n:quit\n", text=True, capture_output=True, check=True, timeout=30)
    assert "AOT object reused" in session.stdout, session
    report = subprocess.run([output], check=True, capture_output=True, text=True, timeout=15).stderr
    assert "payload copied: 128 bytes | shared 4032 bytes" in report and "old slots copied 0 bytes" in report, report
    for budget, limit in (("--blob-bytes", "63"), ("--blob-live-bytes", "200")):
        original = run("start-jit", budget, limit, loop, error="E_LIMIT")
        assert original == run("start-jit", reserve_blob, budget, limit, loop, error="E_LIMIT"), original

    source.write_text("""var text = "!"
var kept: List[Text] = []
for i in range(5):
    kept.append(text)
    text = "я" + text
assert text == "яяяяя!"
assert kept[0] == "!" and kept[1] == "я!" and kept[4] == "яяяя!"
""")
    assert "exclusive reserve" not in run("check", reserve_blob, "--data-cost", source)[1]
    assert run("start-jit", reserve_blob, "--data-cost", source) == run("start-jit", "--data-cost", source)
    source.write_text("""var text = ""
for i in range(33000):
    text = text + "я"
assert text.scalar_length() == 33000
assert text.byte_length() == 66000
""")
    report = run("start-jit", reserve_blob, "--data-cost", source)[1]
    assert "payload copied: 66000 bytes | shared 1088967000 bytes" in report, report
    source.write_text(source.read_text().replace("33000", "600000"))
    assert "exclusive reserve" not in run("check", reserve_blob, "--data-cost", source)[1]
    source.write_text("""val part = "🌱"
var word = "a"
for i in range(3):
    word = word + part
    word = "я" + word
assert word.byte_length() == 19
""")
    plan = run("check", "--data-cost", source)[1]
    jit = run("start-jit", "--data-cost", source)[1]
    for total, last in ((33, 17), (39, 19)):
        assert f"range payload copied: {total} bytes | 3 iterations | last output {last} bytes" in plan, plan
        assert f"payload copied: {total} bytes | shared 0 bytes" in jit, jit
    branch = """function choose(flag: Bool):
    var x = "я"
    if flag:
        x = "ab"
    var s = ""
    for i in range(3):
        s = s + x
    assert s.byte_length() > 0

choose(true)
choose(false)
"""
    source.write_text(branch)
    assert "range payload copied: 12 bytes" in run("check", "--data-cost", source)[1]
    for program in (branch.replace('"ab"', '"abc"'),
                    'var s = "a"\nfor i in range(4):\n    s = s + s\nignore s\n',
                    'var s = ""\nfor i in range(4):\n    s = s + "a"\n    s = "x"\nignore s\n',
                    'var s = ""\nfor i in range(4):\n    if i > 0:\n        s = s + "a"\nignore s\n'):
        source.write_text(program)
        assert "range payload copied" not in run("check", "--data-cost", source)[1], program
    source.write_text('var parts: List[Text] = []\nfor i in range(0):\n    parts.append("x")\nignore "🌱".join(parts)\n')
    assert "payload copied: 0 bytes" in run("check", "--data-cost", source)[1]
    costs = run("start", "--data-cost", loop)[1]
    assert "Text concat (output) | 4160 bytes | calls 64" in costs and "Text join (output) | 128 bytes" in costs
    assert "list work: 2208" in costs
    for driver in ("start", "start-jit"):
        assert run(driver, "--list-work-bytes", "2208", loop) == ("", "")
        err = run(driver, "--list-work-bytes", "2207", loop, error="E_LIMIT")[1]
        assert "data_cost_loop.lsyn:6:9" in err, err
    source.write_text(loop.read_text().replace("range(64)", "range(128)").replace("== 128", "== 256"))
    costs = run("start", "--data-cost", source)[1]
    assert "Text concat (output) | 16512 bytes" in costs and "Text join (output) | 256 bytes" in costs
    assert "list work: 4384" in costs

    source.write_text("""function build():
    var a = [1]
    var b = [1]
    var c = [1]
    var d = [1]
    var e = [1]
    for i in range(8):
        a.insert(0, i)
        b.insert(b.length(), i)
        c = [i] + c
        d = d + [i]
        val old = e
        e.append(i)
        assert old.length() > 0
    assert a.length() == b.length() and c.length() == d.length() and e.length() == 9
build()
""")
    plan = run("check", "--data-cost", source)[1]
    assert plan.count(warning) == 3 and "repeated insertion" in plan and "left operand" in plan, plan
    assert "each append" in plan and "save length()" in plan, plan
    costs = run("start", "--data-cost", source)[1]
    jit_costs = run("start-jit", "--data-cost", source)[1]
    assert logical_rows(jit_costs) == costs.splitlines()[1:], jit_costs
    # Front and back insertion and right extension grow the same buffers.
    # Shifts and the added suffix do not count as relocation of old slots.
    assert jit_costs.count("new slot buffers: 4 | reserved 240 bytes | old slots copied 120 bytes") == 3, jit_costs
    assert "new slot buffers: 8 | reserved 352 bytes | old slots copied 64 bytes" in jit_costs, jit_costs
    for expected in ("insert (shift) | 1472", "insert (reuse) | 320", "list concat (reuse) | 1440",
                     "list concat (reuse) | 320", "append (materialize) | 2016"):
        assert expected in costs, costs

    source.write_text("""function build():
    var text = ""
    var buffer = b""
    var parts: List[Text] = []
    for i in range(8):
        text = "a"
        text = text + "b"
        buffer = buffer + b""
        parts.append(text)
        if i == 7:
            buffer = buffer + b"end"
            break
    assert "".join(parts).byte_length() == 16
    assert buffer.byte_length() == 3
build()
""")
    assert warning not in run("check", "--data-cost", source)[1]
    run("start", source)

    # The warning must survive the 20-site cap and forwarding through a branch.
    source.write_text('var v = [0]\n' + 'v.append(1)\n' * 24 + """var acc = b""
for i in range(8):
    if i > 0:
        acc = b"x" + acc
assert acc.byte_length() == 7
""")
    plan = run("check", "--data-cost", source)[1]
    assert plan.count(warning) == 1 and "showing 20 of 25" in plan, plan
    run("start", source)

    # Long value chains must not consume the native call stack. Only the
    # version with a back edge feeds the last result into the first concat.
    for repeated in (False, True):
        header = "    for i in range(2):\n" if repeated else ""
        indent = "        " if repeated else "    "
        source.write_text('function chain():\n    var s = ""\n' + header +
                          (indent + 's = s + "a"\n') * 5000 +
                          '    assert s.byte_length() > 0\nchain()\n')
        plan = run("check", "--data-cost", source)[1]
        assert "showing 20 of 5000" in plan and plan.count(warning) == (20 if repeated else 0), plan

    source.write_text("""val s = "яxyz"
assert s.try_slice(0, 5) == Err(SequenceError.OutOfBounds)
assert s.try_slice(0, 2) == Ok("яx")
val bytes = b"abc"
assert bytes.try_slice(0, 0) == Ok(b"")
assert bytes.try_slice(0, 4) == Err(SequenceError.OutOfBounds)
""")
    slices = run("start-jit", "--data-cost", source)[1]
    assert slices.count("slice (output)") == 2 and "Text slice (output) | 3 bytes" in slices, slices
    assert "Bytes slice (output) | 0 bytes | calls 1" in slices and "OutOfBounds" not in slices, slices

    source.write_text("""val a: List[UInt[16]] = [1, 2, 3, 4]
ignore a.try_slice(0, 5)
ignore a.try_slice(0, 4, 0)
ignore a.try_slice(1, 1)
ignore a.try_slice(0, 4, 2)
ignore a[:]
val b: Array[UInt[8], 3] = array.fill(1, 3)
ignore b.try_slice(0, 3)
""")
    slices = run("start-jit", "--data-cost", source)[1]
    assert slices.count("list/array slice (materialize)") == 4, slices
    assert "reserved 8 bytes | old slots copied 0 bytes" in slices, slices
    for size in (0, 3, 4, 8):
        assert f"new slot buffers: {int(size > 0)} | reserved {size} bytes | old slots copied {size} bytes" in slices, slices
    assert "try_slice(0, 5)" not in slices and "try_slice(0, 4, 0)" not in slices, slices
    app = Path(work) / "slices"
    run("build", "--data-cost", source, app)
    standalone = subprocess.run([app], capture_output=True, text=True, check=True, timeout=15)
    assert standalone.stderr.splitlines() == [line.replace("JIT totals", "AOT totals")
        for line in slices.splitlines() if not line.startswith("   |")], standalone.stderr

    source.write_text("""function change():
    var a: List[UInt[16]] = [1, 2, 3, 4]
    val before = [a]
    a[1] = 9
    val updated = [a]
    ignore a.remove_at(1)
    a[0] = 8
    ignore a.remove_at(1)
    assert a.length() == 2 and before[0][1] == 2 and updated[0][1] == 9
change()
""")
    updates = run("start-jit", "--data-cost", source)[1]
    assert "reserved 8 bytes | old slots copied 6 bytes" in updates, updates
    assert "reserved 6 bytes | old slots copied 6 bytes" in updates, updates
    assert updates.count("new slot buffers: 0") == 2, updates

    source.write_text("""function sum(n: Int) -> UInt[64]:
    var a = [n]
    a.append(n)
    return a.length()

function fork() -> UInt[64]:
    effects [suspend]
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => sum(2))
        val last = group.spawn(() => sum(3))
        (group.join(first), group.join(last))
    return a + b

assert fork() == 4
""")
    tasks = run("start-jit", "--data-cost", source)[1]
    assert "list work: 224" in tasks and "task group (group total) | 224 bytes | calls 1" in tasks, tasks
    assert "append" not in tasks and "list literal" not in tasks, tasks
    # Worker one spends 72 of 90 before failure. The parent cannot refund
    # the unobserved second worker's reserved share of 90.
    for failed in check_credit(180, "append (reuse) needs 40 logical bytes, 18 remaining", ["--data-cost"]):
        assert "list work: 162 |" in failed and " | 162 bytes |" in failed, failed
        assert "without a completed site" not in failed and "main.lsyn:3:5" in failed, failed
        if "AOT totals" not in failed:
            assert "a.append(n)" in failed, failed

    source.write_text("""val b: Array[UInt[8], 4096] = array.fill(97, 4096)
val raw = b.to_bytes()
ignore b[:].to_array(4096)
match raw.to_array(4096):
    case Some(a):
        assert a.to_bytes() == raw
    case None:
        assert false
""")
    arrays = run("start-jit", "--data-cost", source)[1]
    assert arrays.count("array (materialize) | 135200 bytes") == 3 and "raw.to_array" in arrays, arrays
    assert arrays.count("reserved 4096 bytes | old slots copied 0 bytes") == 2, arrays
    assert arrays.count("reserved 4096 bytes | old slots copied 4096 bytes") == 2, arrays
    assert logical_rows(arrays) == run("start", "--data-cost", source)[1].splitlines()[1:], arrays


def execute(path, *args, status=0):
    p = subprocess.run([path, *args], input="", text=True, capture_output=True, timeout=15)
    assert p.returncode == status, p
    return p.stdout, p.stderr


assert "--data-cost" in run("--help", "build")[0]
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    app = root / "probe"
    source = root / "main.lsyn"
    def profiles():
        interpreted = run("start", "--data-cost", source)[1]
        native = run("start-jit", "--data-cost", source)[1]
        assert logical_rows(native) == interpreted.splitlines()[1:], (native, interpreted)
        run("build", "--data-cost", source, app)
        source.unlink()
        _, built = execute(app)
        assert built.splitlines() == [line.replace("JIT totals", "AOT totals") for line in native.splitlines()
                                      if not line.startswith("   |")], built
        return interpreted, native, built

    # Propagate conversion widths through concat, join and range reservations.
    def plan_for(program, *flags):
        source.write_text(program)
        return run("check", "--data-cost", *flags, source)[1]

    packet = """val block = array.fill(65 as UInt[8], 41)
val x = block.to_bytes(3)
val n: UInt[13] = 257
val y = n.to_be_bytes()
val z = x + y
assert z.byte_length() == 5
"""
    for capacity, slots in [(41, 0), (5000, 165032)]:
        program = packet.replace("41)", f"{capacity})")
        planned = plan_for(program, "--blob-bytes", "5")
        peak = f"List {slots}, Text/Bytes 10, Int 0"
        assert "entry peak live if completed: " + peak in planned, planned
        for size in (2, 3, 5):
            assert f"payload copied: {size} bytes" in planned, planned
        for report in profiles():
            assert "peak live: " + peak in report, report
            if "measured Text/Bytes" in report:
                assert "copied 10 bytes | shared 0 bytes" in report, report
    limited = plan_for(packet, "--blob-bytes", "2", "--blob-live-bytes", "4")
    assert "needs 3 bytes, limit 2" in limited and "needs 5 bytes, limit 2" in limited, limited
    assert "needs 2 logical bytes, 3 charged, 1 remaining" in limited, limited
    for mode in ("start", "start-jit"):
        assert "main.lsyn:2:9" in run(mode, "--blob-bytes", "2", source, error="E_LIMIT")[1]
        assert "main.lsyn:4:9" in run(mode, "--blob-live-bytes", "4", source, error="E_LIMIT")[1]
    invalid = plan_for(packet.replace("to_bytes(3)", "to_bytes(18446744073709551615)"))
    assert "E_INDEX if reached: prefix length 18446744073709551615 exceeds array length 41" in invalid, invalid
    assert "payload copied: 5 bytes" not in invalid, invalid
    dynamic = """function make(borrow a: Array[UInt[8], 7], n: UInt[64], x: UInt[13]) -> Bytes:
    return a.to_bytes(n) + x.to_le_bytes()

val a = array.fill(0 as UInt[8], 7)
assert make(a, 2, 1).byte_length() == 4
"""
    bounded = plan_for(dynamic, "--blob-bytes", "4")
    assert "dynamic prefix: at most 7 bytes on success | may exceed --blob-bytes limit 4" in bounded, bounded
    assert bounded.count("payload copied:") == 1 and "payload copied: 2 bytes" in bounded, bounded
    # The prefix fits seven bytes, but the encoded field adds two more.
    bounded = plan_for(dynamic, "--blob-bytes", "7")
    assert bounded.count("may exceed") == 1 and "output size: 2 to 9 bytes | may exceed" in bounded, bounded
    assert "may exceed" not in plan_for(dynamic, "--blob-bytes", "9")

    packet_bounds = """function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires n <= 6
    val part = block.to_bytes(1 + 2 * n)
    val field = b"F" + part
    return b"|".join([b"ID", field, b"!"])

val a = array.fill(65 as UInt[8], 32)
assert pack(a, 0).byte_length() == 7
assert pack(a, 3).byte_length() == 13
assert pack(a, 6).byte_length() == 19
"""
    report = plan_for(packet_bounds, "--blob-bytes", "16")
    assert "output size: 2 to 14 bytes" in report and report.count("may exceed") == 1, report
    assert "output size: 7 to 19 bytes | may exceed --blob-bytes limit 16" in report, report
    assert "field 2: 2 to 14 bytes: " in report and "main.lsyn:4:22" in report, report
    assert report.count("field 1: 2 bytes: ") == report.count("separators: 2 bytes: ") == 2, report
    assert "field 2: 14 bytes: " in report.split("return size: 19 bytes")[-1], report
    for mode in ("start", "start-jit"):
        error = run(mode, "--blob-bytes", "16", source, error="E_LIMIT")[1]
        assert "main.lsyn:5:12" in error, error
    for report in profiles():
        assert "Bytes join (output) | 39 bytes | calls 3 | max 19" in report, report
        assert "Bytes concat (output) | 24 bytes | calls 3 | max 14" in report, report

    def check_call_sizes():
        # Extracting fields and joining them in separate functions preserves
        # bounds, without treating a returned payload as an extra allocation.
        packet_calls = """function field(borrow block: Array[UInt[8], 32], used: UInt[64]) -> Bytes:
    return b"F" + block.to_bytes(used)

function assemble(borrow parts: List[Bytes], borrow sep: Bytes) -> Bytes:
    return sep.join(parts)

function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires n <= 6
    val item = field(block, 1 + 2 * n)
    return assemble([b"ID", item, b"!"], b"|")

val a = array.fill(65 as UInt[8], 32)
val x = pack(a, 3) + b"."
val y = pack(a, 6) + b"."
assert x.byte_length() == 14
assert y.byte_length() == 20
"""
        report = plan_for(packet_calls, "--blob-bytes", "16")
        for row in ("return size: 2 to 14 bytes", "return size: 7 to 19 bytes | upper bound above --blob-bytes limit 16",
                    "return size: 13 bytes", "return size: 19 bytes | result above --blob-bytes limit 16",
                    "payload copied: 14 bytes", "needs 20 bytes, limit 16"):
            assert row in report, report
        assert report.count("payload copied:") == 1, report
        for report in profiles():
            assert "Bytes join (output) | 32 bytes | calls 2 | max 19" in report, report
            if "measured Text/Bytes" in report:
                assert "sites 5 | copied 108 bytes" in report, report

        text_lengths = plan_for("""function parts(borrow text: Text) -> List[Text]:
    return [text, "я"]

function label(borrow text: Text) -> Text:
    return ":".join(parts(text))

function payload(borrow buf: Array[UInt[8], 16], borrow text: Text) -> Bytes:
    return buf.to_bytes(text.byte_length())

val buf = array.fill(65 as UInt[8], 16)
val name = label("й")
val result = payload(buf, name)
assert (result + b"!").byte_length() == 6
""")
        assert text_lengths.count("return size: 5 bytes") == 2, text_lengths
        assert "payload copied: 6 bytes" in text_lengths, text_lengths
        for report in profiles():
            assert "Text join (output) | 5 bytes" in report and "Bytes from array (output) | 5 bytes" in report, report
        for depth in (8, 9):
            chain = "function f0(borrow x: Bytes) -> Bytes:\n    return x\n\n"
            for i in range(1, depth):
                chain += f"function f{i}(borrow x: Bytes) -> Bytes:\n    return f{i-1}(x)\n\n"
            report = plan_for(chain + f'val data = f{depth-1}(b"abc") + b"!"\nassert data.byte_length() == 4\n')
            assert ("payload copied: 4 bytes" in report) == (depth == 8), report

        exits = """function choose(borrow data: Bytes, cond: Bool) -> Bytes:
    if cond:
        return data
    return b"!" + data

function pad(borrow data: Bytes, cond: Bool) -> Bytes:
    return choose(data, cond) + b".."

val a = pad(b"abc", true)
val b = pad(b"x", false)
assert a.byte_length() == 5
assert b.byte_length() == 4
"""
        report = plan_for(exits)
        assert "return size: 5 to 6 bytes" in report and "return size: 3 to 4 bytes" in report, report
        # Unknown slice on one return path prevents using the other as an exact summary.
        unknown = plan_for(exits.replace('return b"!" + data', 'return data[1:]'))
        assert "return size:" not in unknown, unknown
        recursive = plan_for("""function grow(n: UInt[64]) -> Bytes:
    if n == 0:
        return b"x"
    return grow(n - 1) + b"."
assert (grow(2) + b"!").byte_length() == 4
""")
        assert "return size:" not in recursive and "payload copied:" not in recursive, recursive

        fixed = """function expand(borrow data: Bytes) -> Bytes:
    var out = b""
    for i in range(3):
        out = out + data
    return out

function unit() -> Bytes:
    return b"ab"
var result = b""
for j in range(3):
    result = result + unit()
assert result == expand(b"ab")
val composite = expand(b"xy") + b"."
assert composite.byte_length() == 7
"""
        report = plan_for(fixed, "--optimize-data")
        assert "with exclusive reserve: 6 bytes copied" in report and "payload copied: 7 bytes" in report, report
        assert report.count("return size: 6 bytes") == 2, report
        actual = run("start-jit", "--data-cost", "--optimize-data", source)[1]
        assert "payload copied: 6 bytes | shared 6 bytes" in actual, actual
        run("build", "--optimize-data", "--data-cost", source, app)
        assert "payload copied: 6 bytes | shared 6 bytes" in execute(app)[1]
        carried = plan_for("""function echo(borrow x: Bytes) -> Bytes:
    return x
var x = b"x"
for i in range(4):
    x = x + echo(x)
assert x.byte_length() == 16
""", "--optimize-data")
        assert "exclusive reserve" not in carried and "return size:" not in carried, carried

    check_call_sizes()

    def check_length_calls():
        packet = """function encoded_length(n: UInt[64]) -> UInt[64]:
    return 1 + n * 2

function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires n <= 6
    val used = encoded_length(n)
    return block.to_bytes(used)

val block = array.fill(65 as UInt[8], 32)
val small = pack(block, 3)
val large = pack(block, 6)
assert small.byte_length() == 7
assert large.byte_length() == 13
"""
        plan = plan_for(packet, "--blob-bytes", "12")
        assert "dynamic prefix: 1 to 13 bytes on success" in plan, plan
        assert "return size: 7 bytes" in plan, plan
        assert "return size: 13 bytes | result above --blob-bytes limit 12" in plan, plan
        small, large = plan.split("return size: 7 bytes", 1)[1].split("return size: 13 bytes", 1)
        assert "prefix copied here" not in small and "length computed here" not in small, plan
        assert "prefix copied here:" in large and "main.lsyn:7:12" in large, plan
        assert "size depends on this call:" in large and "main.lsyn:6:16" in large, plan
        assert "length computed here:" in large and "main.lsyn:2:14" in large, plan
        assert plan.count("length computed here:") == 2, plan
        for mode in ("start", "start-jit"):
            error = run(mode, "--blob-bytes", "12", source, error="E_LIMIT")[1]
            assert "needs 13 bytes" in error and "main.lsyn:7:12" in error, error
        for report in profiles():
            assert "Bytes from array (output) | 20 bytes | calls 2 | max 13" in report, report

        for flags in ((), ("--blob-bytes", "13")):
            quiet = plan_for(packet, *flags)
            assert "prefix copied here" not in quiet and "length computed here" not in quiet, quiet

        helper, body = packet.split("\n\n", 1)
        source.with_name("wire.lsyn").write_text("module wire\npublic " + helper + "\n")
        imported = "import wire\n\n" + body.replace("encoded_length(", "wire.encoded_length(")
        plan = plan_for(imported, "--blob-bytes", "12")
        assert "wire.lsyn:3:14" in plan and "return 1 + n * 2" in plan, plan

        nested = """function fields(n: UInt[64]) -> UInt[64]:
    return n * 2

function size(n: UInt[64]) -> UInt[64]:
    return fields(n) + 1

function pack(borrow a: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    return a.to_bytes(size(n))

function wrap(borrow a: Array[UInt[8], 32]) -> Bytes:
    return pack(a, 6)

val a = array.fill(0 as UInt[8], 32)
ignore wrap(a)
"""
        plan = plan_for(nested, "--blob-bytes", "12")
        chain = plan.split("ignore wrap(a)")[-1]
        assert "result above --blob-bytes limit 12" in chain, plan
        for line in (11, 8, 8, 5, 5, 2):
            assert f"main.lsyn:{line}:" in chain, plan
            chain = chain.split(f"main.lsyn:{line}:", 1)[1]
        deeper = nested.replace("return n * 2", "return scale(n)") + """
function scale(n: UInt[64]) -> UInt[64]:
    return n * 2
"""
        plan = plan_for(deeper, "--blob-bytes", "12")
        chain = plan.split("ignore wrap(a)")[-1]
        assert "return scale(n)" in chain and "return n * 2" not in chain, plan

        # Byte lengths and element counts have different units. Also check
        # two invocations of a wrapper reaching different numeric returns.
        plan = plan_for("""function wrap(borrow text: Text) -> Text:
    return "[" + text + "]"

function size(borrow text: Text) -> UInt[64]:
    return text.byte_length()

function width(borrow items: List[Bytes]) -> UInt[64]:
    return items.length() * 2

function clipped(n: UInt[64]) -> UInt[64]:
    if n > 6:
        return 12
    return n * 2

function suffix(used: UInt[64]) -> UInt[64]:
    return clipped(used) + 1

val a = array.fill(65 as UInt[8], 32)
assert a.to_bytes(size(wrap("я"))).byte_length() == 4
assert a.to_bytes(width([b"", b"xy", b""])).byte_length() == 6
assert a.to_bytes(suffix(3)).byte_length() == 7
assert a.to_bytes(suffix(9)).byte_length() == 13
""")
        for length in (4, 6, 7, 13):
            assert f"payload copied: {length} bytes" in plan, plan
        for report in profiles():
            for length in (4, 6, 7, 13):
                assert f"Bytes from array (output) | {length} bytes" in report, report

        # The first pass sees i == 0. A backedge reopens the other return.
        plan = plan_for("""function width(n: UInt[64]) -> UInt[64]:
    if n == 0:
        return 2
    return 7

function pack(borrow a: Array[UInt[8], 32], count: UInt[64]) -> UInt[64]:
    var i: UInt[64] = 0
    var total: UInt[64] = 0
    while i < count:
        total += a.to_bytes(width(i)).byte_length()
        i += 1
    return total

val a = array.fill(0 as UInt[8], 32)
assert pack(a, 3) == 16
""", "--blob-bytes", "5")
        assert "2 to 7 bytes on success | may exceed --blob-bytes limit 5" in plan, plan
        assert "return 2" not in plan and "return 7" in plan, plan
        assert "branch with the highest estimated size:" in plan and "main.lsyn:4:5" in plan, plan
        for report in profiles():
            assert "Bytes from array (output) | 16 bytes | calls 3 | max 7" in report, report

        plan = plan_for("""function width(n: UInt[64]) -> UInt[64]:
    if n == 0:
        return 2
    return width(n - 1) + 1

val a = array.fill(0 as UInt[8], 32)
assert a.to_bytes(width(3)).byte_length() == 5
""")
        assert "dynamic prefix:" in plan and "payload copied:" not in plan, plan
        for n, expected in [(7, "payload copied: 15 bytes"), (20, "prefix length 41 exceeds array length 32"),
                            (2**64 - 1, "dynamic prefix:")]:
            plan = plan_for(f"""function count(n: UInt[64]) -> UInt[64]:
    return n * 2 + 1
val a = array.fill(0 as UInt[8], 32)
ignore a.to_bytes(count({n}))
""")
            assert expected in plan, plan

    check_length_calls()

    def check_fields():
        text = """val part = "я"
var fields = [part, "abc"] + ["😊", part]
fields.append("x")
assert "—".join(fields).byte_length() == 24
"""
        report = plan_for(text, "--blob-bytes", "23")
        for i, size in enumerate((2, 3, 4, 2, 1), 1):
            assert f"field {i}: {size} byte" in report, report
        assert "separators: 12 bytes:" in report and report.count("main.lsyn:1:12") == 2, report
        for profile in profiles():
            assert "Text join (output) | 24 bytes" in profile, profile
        for flags in ((), ("--blob-bytes", "24")):
            quiet = plan_for(text, *flags)
            assert "field 1:" not in quiet and "separators: 12" not in quiet, quiet

        report = plan_for("""val parts = [b"a", b"b", b"c", b"d", b"e", b"fg", b"hij", b"klmn"]
assert b"|".join(parts).byte_length() == 21
""", "--blob-bytes", "20")
        assert "field 5: 1 byte:" in report and "field 6:" not in report, report
        assert "remaining components: 9 bytes:" in report and "separators: 7 bytes:" in report, report

        report = plan_for("""val a = array.fill(65 as UInt[8], 32)
val packet = b"x" + a.to_bytes(6) + b"END"
assert packet.byte_length() == 10
""", "--blob-bytes", "9")
        assert report.count("field 1: 1 byte:") == 1 and "field 2: 6 bytes:" in report, report
        assert "field 3: 3 bytes:" in report and "main.lsyn:2:21" in report, report

    check_fields()

    variable_join = """function frame(borrow a: Array[UInt[8], 32], flag: Bool, n: UInt[64]) -> Bytes:
    requires n <= 3
    val parts = if flag:
        [b"a"]
    else:
        [b"bb", b"", b"c"]
    val separator = a.to_bytes(n)
    return separator.join(parts)

val a = array.fill(65 as UInt[8], 32)
assert frame(a, true, 3).byte_length() == 1
assert frame(a, false, 3).byte_length() == 9
"""
    report = plan_for(variable_join, "--blob-bytes", "8")
    assert "output size: 1 to 9 bytes | may exceed" in report, report
    assert "list items: 1 to 3 bytes:" in report and "separators: 0 to 6 bytes:" in report, report
    assert "field 1:" not in report, report
    for report in profiles():
        assert "Bytes join (output) | 10 bytes | calls 2 | max 9" in report, report
    report = plan_for("""function edges(borrow sep: Bytes) -> Bytes:
    val empty: List[Bytes] = []
    return sep.join(empty) + sep.join([b"abc"])
assert edges(b"-") == b"abc"
""")
    assert "payload copied: 0 bytes" in report and report.count("payload copied: 3 bytes") == 2, report

    variable_loop = """function repeat(borrow a: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires n <= 3
    val part = a.to_bytes(n + 1)
    var output = b"!"
    for i in range(4):
        output = output + part
    return output + b"."

val a = array.fill(65 as UInt[8], 32)
assert repeat(a, 2).byte_length() == 14
"""
    report = plan_for(variable_loop, "--blob-bytes", "4")
    assert "range output: 14 to 44 bytes | 4 iterations | last output size: 5 to 17 bytes" in report, report
    assert "may exceed --blob-bytes limit 4 from iteration 1" in report, report
    assert "iteration 4 | needs at least 5 bytes, limit 4" in report, report
    assert report.count("first possible limit crossing in loop") == 1, report
    assert "first estimated limit crossing in loop" not in report, report
    assert "upper bound: iteration start 1 byte | this operation adds 4 bytes" in report, report
    assert "lower bound: iteration start 4 bytes | this operation adds 1 byte" in report, report
    assert "output size: 6 to 18 bytes" in report, report
    assert "exclusive reserve" not in plan_for(variable_loop, "--optimize-data")
    for report in profiles():
        assert "Bytes concat (output) | 34 bytes | calls 4 | max 13" in report, report
    many = 2**64 - 2
    report = plan_for(variable_loop.replace("range(4)", f"range({many})"))
    assert f"range output: {many + many*(many+1)//2} to {many + 2*many*(many+1)} bytes" in report, report
    assert "output size: 6 to 18 bytes" not in report, report
    ceiling = sys.maxsize - 1
    wide = plan_for(variable_loop.replace("range(4)", f"range({many})"), "--blob-bytes", str(ceiling))
    assert f"from iteration {ceiling//4+1} | upper bound: iteration start {ceiling-1} bytes" in wide, wide
    assert f"iteration {ceiling} | needs at least {ceiling+1} bytes" in wide, wide
    assert f"lower bound: iteration start {ceiling} bytes | this operation adds 1 byte" in wide, wide

    def check_loop_growth():
        packet = """var packet = b"H"
for i in range(4):
    packet = packet + b"ab"
    packet = b"!" + packet
assert packet.byte_length() == 13
"""
        def check_order(report, first, second):
            # The live peak can point to the same site before the growth report.
            sites = [line for line in report.splitlines() if "concat: output is the sum" in line]
            assert report.count(marker) == 1 and marker in sites[0], report
            assert first in sites[0] and second in sites[1], report

        marker = "first estimated limit crossing in loop"
        # At the second operation, the input is exactly at the limit.
        for flags in ((), ("--optimize-data",)):
            report = plan_for(packet, "--blob-bytes", "6", *flags)
            check_order(report, "main.lsyn:4:19", "main.lsyn:3:21")
            assert ("iteration 2 | needs 7 bytes, limit 6 | iteration start 4 bytes | "
                    "added earlier this iteration 2 bytes | this operation adds 1 byte") in report, report
            assert "iteration start 7 bytes | this operation adds 2 bytes | input already above limit" in report, report
            for mode in ("start", "start-jit"):
                error = run(mode, "--blob-bytes", "6", *flags, source, error="E_LIMIT")[1]
                assert "needs 7 bytes" in error and "main.lsyn:4:19" in error, error
        for flags in ((), ("--blob-bytes", "13")):
            quiet = plan_for(packet, *flags)
            assert "iteration start" not in quiet and "this operation adds" not in quiet, quiet
            assert "limit crossing in loop" not in quiet, quiet
        # Both sites cross on iteration two. The first instruction wins.
        tied = plan_for(packet, "--blob-bytes", "5")
        check_order(tied, "main.lsyn:3:21", "main.lsyn:4:19")
        # Each loop is ranked separately, even with many unrelated sites.
        extra = packet.replace("packet", "second")
        crowded = plan_for('ignore b"x" + b"y"\n' * 24 + packet + extra, "--blob-bytes", "6")
        assert crowded.count(marker) == 2 and "showing 20 of" in crowded, crowded
        assert crowded.index("main.lsyn:28:19") < crowded.index("main.lsyn:33:19"), crowded
        # The inner concat executes before the outer one on the same line.
        nested = plan_for("""var out = b"a"
for i in range(4):
    out = b"!" + (out + b"bb")
""", "--blob-bytes", "5")
        check_order(nested, "main.lsyn:3:23", "main.lsyn:3:16")
        # A conversion may precede the accumulator, even for an unknown count.
        prefix = plan_for("""function pack(borrow a: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires n <= 6
    var out = b"H"
    for i in range(4):
        out = out + a.to_bytes(n)
    return out
val a = array.fill(0 as UInt[8], 32)
ignore pack(a, 6)
""", "--blob-bytes", "5")
        assert "first possible limit crossing in loop | Bytes from array" in prefix, prefix
        assert "dynamic prefix: at most 6 bytes" in prefix, prefix
        report = plan_for(packet.replace('b"H"', '"я"').replace('b"ab"', '"😊"')
                          .replace('b"!"', '"!"').replace("== 13", "== 22"), "--blob-bytes", "5")
        assert "iteration 1 | needs 6 bytes, limit 5 | iteration start 2 bytes | this operation adds 4 bytes" in report, report
        assert "iteration start 2 bytes | added earlier this iteration 4 bytes | this operation adds 1 byte | input already above limit" in report, report

    check_loop_growth()

    def check_loop_calls():
        nested = """function frame(borrow a: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    val tag = a.to_bytes(n)
    return tag + b"END"

function check_field(borrow a: Array[UInt[8], 32], n: UInt[64]) -> UInt[64]:
    return frame(a, n).byte_length()

val a = array.fill(65 as UInt[8], 32)
var output = b"H"
for i in range(4):
    assert check_field(a, 4) == 7
    output = output + b"ab"
assert output.byte_length() == 9
"""
        first = "first estimated limit crossing in loop | direct call"
        for flags in ((), ("--optimize-data",)):
            report = plan_for(nested, "--blob-bytes", "6", *flags)
            assert report.count(first) == 1 and "main.lsyn:11:12" in report.splitlines()[1], report
            assert "inside call: exceeds --blob-bytes if reached: iteration 1 | needs 7 bytes" in report, report
            assert report.index("called here:") < report.index("main.lsyn:6:12") < report.index("value built here:") < report.index("main.lsyn:3:16"), report
            for mode in ("start", "start-jit"):
                error = run(mode, "--blob-bytes", "6", *flags, source, error="E_LIMIT")[1]
                assert "needs 7 bytes" in error and "main.lsyn:3:16" in error, error
        for flags in ((), ("--blob-bytes", "9")):
            quiet = plan_for(nested, *flags)
            assert "inside call:" not in quiet and "limit crossing in loop" not in quiet, quiet

        # A small return value does not bound temporary storage. The caller
        # only guarantees n <= 4, so the warning must remain conditional.
        bounded = """function frame(borrow a: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    val tag = a.to_bytes(n)
    ignore tag + b"END"
    return b"ok"
function repeat(borrow a: Array[UInt[8], 32], n: UInt[64]):
    requires n <= 4
    for i in range(3):
        ignore frame(a, n)
val a = array.fill(0 as UInt[8], 32)
repeat(a, 2)
"""
        report = plan_for(bounded, "--blob-bytes", "6")
        assert "first possible limit crossing in loop | direct call" in report and first not in report, report
        assert "last output size: 3 to 7 bytes | may exceed --blob-bytes limit 6 from iteration 1" in report, report
        assert "return size: 2 bytes" in report, report
        run("start", "--blob-bytes", "6", source)
        source.write_text(bounded.replace("repeat(a, 2)", "repeat(a, 4)"))
        assert "main.lsyn:3:16" in run("start", "--blob-bytes", "6", source, error="E_LIMIT")[1]

        growing = """function append(borrow data: Bytes) -> Bytes:
    return data + b"ab"
function wrap(borrow data: Bytes) -> Bytes:
    return b"!" + append(data)
var packet = b"H"
for i in range(4):
    packet = wrap(packet)
assert packet.byte_length() == 13
"""
        for limit, line, added in [(5, 2, 2), (6, 4, 1)]:
            report = plan_for(growing, "--blob-bytes", str(limit))
            assert first in report and f"iteration 2 | needs {limit+1} bytes" in report, report
            assert f"this operation adds {added} byte" in report, report
            assert f"main.lsyn:{line}:17" in report.split("value built here:")[1].splitlines()[0], report
            for mode in ("start", "start-jit"):
                error = run(mode, "--blob-bytes", str(limit), source, error="E_LIMIT")[1]
                assert f"main.lsyn:{line}:17" in error, error

        # A temporary may exceed the budget even when the helper returns Unit.
        inspect = """function inspect(borrow data: Bytes):
    ignore data + b"***"
var packet = b"H"
for i in range(4):
    inspect(packet)
    packet = packet + b"ab"
assert packet.byte_length() == 9
"""
        report = plan_for(inspect, "--blob-bytes", "6")
        assert first in report and "iteration 3 | needs 8 bytes" in report, report
        assert report.index("main.lsyn:5:5") < report.index("main.lsyn:6:21"), report
        for mode in ("start", "start-jit"):
            assert "needs 8 bytes" in run(mode, "--blob-bytes", "6", source, error="E_LIMIT")[1]
        conditional = inspect.replace('ignore data + b"***"', 'if data.byte_length() == 42:\n        ignore b"abcd" + b"efg"')
        assert "inside call:" not in plan_for(conditional, "--blob-bytes", "6")
        identity = growing.replace('return data + b"ab"', 'return data').replace('return b"!" + append(data)', 'return append(data)')
        assert "inside call:" not in plan_for(identity, "--blob-bytes", "1")

    check_loop_calls()

    def check_call_branches():
        step = """function step(borrow packet: Bytes, n: UInt[64]) -> Bytes:
    if n <= 3:
        return packet + b"x"
    return packet + b"END"

"""
        loop = """var packet = b"H"
for i in range(4):
    packet = step(packet, 4)
assert packet.byte_length() == 13
"""
        first = "first estimated limit crossing in loop | direct call"
        for n, line, column, iteration, size in [(3, 3, 23, 4, 5), (4, 4, 19, 2, 7)]:
            program = step + loop.replace("packet, 4", f"packet, {n}")
            for flags in ((), ("--optimize-data",)):
                report = plan_for(program, "--blob-bytes", "4", *flags)
                assert first in report and f"iteration {iteration} | needs {size} bytes" in report, report
                where = f"main.lsyn:{line}:{column}"
                assert where in report.split("value built here:")[1].splitlines()[0], report
                for mode in ("start", "start-jit"):
                    error = run(mode, "--blob-bytes", "4", *flags, source, error="E_LIMIT")[1]
                    assert where in error and f"needs {size} bytes" in error, error
        short = step + loop.replace("packet, 4", "packet, 3").replace("== 13", "== 5")
        assert "inside call:" not in plan_for(short, "--blob-bytes", "5")
        run("start", "--blob-bytes", "5", source)

        # Two calls in one loop must not share the selected return.
        twice = step + loop.replace("packet = step(packet, 4)",
                                    "packet = step(packet, 3)\n    packet = step(packet, 4)").replace("== 13", "== 17")
        for limit, caller, origin in [(4, 9, "4:19"), (5, 8, "3:23")]:
            report = plan_for(twice, "--blob-bytes", str(limit))
            assert f"main.lsyn:{caller}:14" in report.splitlines()[1], report
            assert f"main.lsyn:{origin}" in report.split("value built here:", 1)[1].splitlines()[0], report
            error = run("start-jit", "--blob-bytes", str(limit), source, error="E_LIMIT")[1]
            assert f"main.lsyn:{origin}" in error, error

        # Only one side is feasible for every value in the first interval.
        bounded = step + """function work(n: UInt[64]) -> Bytes:
    requires n >= 4
    var packet = b"H"
    for i in range(4):
        packet = step(packet, n)
    return packet
assert work(4).byte_length() == 13
"""
        report = plan_for(bounded, "--blob-bytes", "6")
        assert first in report and "iteration 2 | needs 7 bytes" in report, report
        assert "inside call:" not in plan_for(bounded.replace(">= 4", ">= 3"), "--blob-bytes", "6")

        # Extracting a predicate must preserve the branch, including when a
        # second helper negates it or the same predicate is called twice.
        predicate = """function short(n: UInt[64]) -> Bool:
    return n <= 3

function long_field(n: UInt[64]) -> Bool:
    if short(n):
        return false
    return true

"""
        for condition in ("short(n)", "not long_field(n)"):
            program = predicate + twice.replace("if n <= 3:", f"if {condition}:")
            for limit, caller, origin, needed in [(4, 17, "12:19", 5), (5, 16, "11:23", 6)]:
                report = plan_for(program, "--blob-bytes", str(limit))
                assert f"main.lsyn:{caller}:14" in report.splitlines()[1], report
                assert f"main.lsyn:{origin}" in report.split("value built here:", 1)[1].splitlines()[0], report
                for mode in ("start", "start-jit"):
                    error = run(mode, "--blob-bytes", str(limit), source, error="E_LIMIT")[1]
                    assert f"main.lsyn:{origin}" in error and f"needs {needed} bytes" in error, error

        # A range that straddles the comparison cannot select a return.
        indirect = predicate + bounded.replace("if n <= 3:", "if short(n):")
        assert first in plan_for(indirect, "--blob-bytes", "6")
        assert "inside call:" not in plan_for(indirect.replace(">= 4", ">= 3"), "--blob-bytes", "6")
        # A predicate may still have the same answer across multiple exits.
        agreement = """function same(flag: Bool) -> Bool:
    if flag:
        return flag
    return true

""" + bounded.replace("if n <= 3:", "if not same(n == 4):")
        assert first in plan_for(agreement, "--blob-bytes", "6")
        assert "inside call:" not in plan_for(agreement.replace("return true", "return false"), "--blob-bytes", "6")

        recursive = """function small(n: UInt[64]) -> Bool:
    if n == 0:
        return false
    return small(n - 1)

""" + step.replace("if n <= 3:", "if small(n):") + loop
        assert "inside call:" not in plan_for(recursive, "--blob-bytes", "6")
        assert first in plan_for(recursive.replace("step(packet, 4)", "step(packet, 0)"), "--blob-bytes", "6")

        # A known comparison is passed through a Bool parameter. At the
        # merge, the unselected predecessor must not supply a payload.
        by_flag = """function choose(borrow data: Bytes, short: Bool) -> Bytes:
    val tag = if short:
        b"x"
    else:
        b"END"
    return data + tag

function step(borrow packet: Bytes, n: UInt[64]) -> Bytes:
    return choose(packet, not (3 < n))

"""
        for condition in ("not (3 < n)", "false"):
            report = plan_for(by_flag.replace("not (3 < n)", condition) + loop, "--blob-bytes", "6")
            assert "iteration 2 | needs 7 bytes" in report and "main.lsyn:6:17" in report, report
            assert "called here:" in report and "value built here:" in report, report
        assert "inside call:" not in plan_for(by_flag.replace("not (3 < n)", "true") + loop, "--blob-bytes", "6")

        nested_flag = predicate + by_flag.replace("not (3 < n)", "short(n)") + loop
        assert first in plan_for(nested_flag, "--blob-bytes", "6", "--optimize-data")
        # The first visit is not proof that the flag stays true on a backedge.
        varying = by_flag + """var packet = b"H"
var short = true
for i in range(4):
    packet = choose(packet, short)
    short = false
assert packet.byte_length() == 11
"""
        assert "inside call:" not in plan_for(varying, "--blob-bytes", "4")
        forwarded = "function keep(flag: Bool) -> Bool:\n    return flag\n\n" + varying.replace(
            "choose(packet, short)", "choose(packet, keep(short))")
        assert "inside call:" not in plan_for(forwarded, "--blob-bytes", "4")
        assert "needs 5 bytes" in run("start", "--blob-bytes", "4", source, error="E_LIMIT")[1]

    check_call_branches()

    def check_predicate_bounds():
        short = """function short(n: UInt[64]) -> Bool:
    return n <= 3

"""
        packet = """function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires short(n)
    return block.to_bytes(1 + n * 2)

val block = array.fill(65 as UInt[8], 32)
assert pack(block, 3).byte_length() == 7
"""
        for flags in ((), ("--blob-bytes", "7"), ("--optimize-data", "--blob-bytes", "6")):
            plan = plan_for(short + packet, *flags)
            direct = plan_for(short + packet.replace("short(n)", "n <= 3"), *flags)
            if "--optimize-data" in flags:
                # The cost stays identical. The checked expression moves
                # from the helper body to the inline precondition.
                marker = "  upper bound from this condition:"
                def split_condition(report):
                    before, after = report.split(marker)
                    location, code, underline, rest = after.split("\n", 3)
                    return before + rest, (location, code, underline)
                plan, nested = split_condition(plan)
                direct, inline = split_condition(direct)
                assert "main.lsyn:2:14" in nested[0] and "return n <= 3" in nested[1], nested
                assert "main.lsyn:5:16" in inline[0] and "requires n <= 3" in inline[1], inline
            assert plan == direct and "dynamic prefix: 1 to 7 bytes" in plan, plan
        for mode in ("start", "start-jit"):
            source.write_text(short + packet)
            run(mode, "--blob-bytes", "7", source)
            assert "needs 7 bytes" in run(mode, "--blob-bytes", "6", source, error="E_LIMIT")[1]
            source.write_text(short + packet.replace("pack(block, 3)", "pack(block, 4)"))
            error = run(mode, "--blob-bytes", "7", source, error="E_PRECONDITION")[1]
            assert "main.lsyn:5:5" in error, error

        # Intersect conjuncts, but take the hull of all accepting paths.
        for expr, bounds in [("n >= 2 and n <= 3", "5 to 7"),
                             ("n == 1 or n == 7", "3 to 15"),
                             ("not (3 < n)", "1 to 7"),
                             ("n < 4 or n == 20", "1 to 7"),
                             ("n != 0 and n < 6", "3 to 11")]:
            plan = plan_for(short.replace("n <= 3", expr) + packet, "--blob-bytes", "7")
            assert f"dynamic prefix: {bounds} bytes" in plan, plan
        early = """function short(n: UInt[64]) -> Bool:
    if n < 2:
        return true
    return n >= 4 and n <= 6

"""
        assert "1 to 13 bytes" in plan_for(early + packet)
        # One unconstrained true return must cancel a provisional bound.
        unknown = early.replace("return n >= 4 and n <= 6", "return true")
        assert "1 to 31 bytes" in plan_for(unknown + packet)
        recursive = early.replace("return n >= 4 and n <= 6", "return short(n - 1)")
        assert "1 to 31 bytes" in plan_for(recursive + packet)

        wrapped = """function fits(limit: UInt[64], n: UInt[64]) -> Bool:
    return n < limit

function large(n: UInt[64]) -> Bool:
    return not fits(4, n)

"""
        assert "1 to 7 bytes" in plan_for(wrapped + packet.replace("short(n)", "not large(n)"))
        same = """function fits(a: UInt[64], b: UInt[64]) -> Bool:
    return a >= 2 and b <= 4

"""
        assert "5 to 9 bytes" in plan_for(same + packet.replace("short(n)", "fits(n, n)"))
        assertion = packet.replace("requires short(n)", "requires n <= 15\n    assert short(n)")
        combined = short.replace("n <= 3", "n >= 2 and n < 10")
        assert "5 to 19 bytes" in plan_for(combined + assertion)
        run("start", source)
        # The false branch is feasible only for n >= 4.
        branch = packet.replace("requires short(n)", "if short(n):\n        return b\"\"")
        branch = branch.replace("pack(block, 3).byte_length() == 7", "pack(block, 4).byte_length() == 9")
        assert "9 to 31 bytes" in plan_for(short + branch)
        run("start", source)

    check_predicate_bounds()

    def check_arithmetic_guards():
        packet = """function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires 1 + n * 2 <= 7
    return block.to_bytes(n)

val block = array.fill(65 as UInt[8], 32)
assert pack(block, 3).byte_length() == 3
"""
        guard = "1 + n * 2 <= 7"
        for condition, expected in [
                (guard, "at most 3 bytes"), ("7 >= 2 * n + 1", "at most 3 bytes"),
                ("n + n < 7", "at most 3 bytes"), ("10 - n <= 7", "3 to 10 bytes"),
                ("n - 2 < 8", "2 to 9 bytes"), ("n // 3 < 4", "at most 11 bytes"),
                ("n // 3 == 1", "3 to 5 bytes"), ("n * 0 == 0", "at most 32 bytes"),
                ("n * 3 >= 8 and n * 3 < 13", "3 to 4 bytes"),
                ("n * 2 == 6", "payload copied: 3 bytes"),
                ("n + 18446744073709551612 <= 18446744073709551615", "at most 3 bytes"),
                ("n // 18446744073709551615 == 0", "at most 32 bytes")]:
            plain = packet.replace(guard, condition)
            wrapped = ("function fits(n: UInt[64]) -> Bool:\n    return " + condition + "\n\n"
                       + packet.replace(guard, "fits(n)"))
            for code in (plain, wrapped):
                plan = plan_for(code)
                assert expected in plan, (condition, plan)
                run("start", source)
        # A predicate can constrain the expression passed to it.
        wrapped = ("function fits(size: UInt[64]) -> Bool:\n    return size <= 7\n\n"
                   + packet.replace(guard, "fits(1 + n * 2)"))
        branch = packet.replace("requires " + guard, 'if 1 + n * 2 > 7:\n        return b""')
        for code in (packet, wrapped, branch, packet.replace("requires", "assert")):
            plan = plan_for(code, "--blob-bytes", "3", "--optimize-data")
            assert "at most 3 bytes" in plan and "may exceed" not in plan, plan
            assert "may exceed --blob-bytes limit 2" in plan_for(code, "--blob-bytes", "2")

        # A multiplier that can be zero gives no upper bound on the other
        # operand unless the result must be positive.
        for low, expected in [(0, "at most 32 bytes"), (2, "at most 3 bytes")]:
            code = packet.replace("n: UInt[64]", "n: UInt[64], k: UInt[64]").replace(
                guard, f"k >= {low} and k <= 3 and n * k <= 7").replace("pack(block, 3)", "pack(block, 3, 2)")
            assert expected in plan_for(code)
        for mode in ("start", "start-jit"):
            for n, error in [(4, "E_PRECONDITION"), (2**64 - 1, "E_OVERFLOW")]:
                source.write_text(packet.replace("pack(block, 3)", f"pack(block, {n})"))
                run(mode, "--blob-bytes", "3", source, error=error)

        length = """function encoded_length(n: UInt[64]) -> UInt[64]:
    return 1 + n * 2

"""
        indirect = packet.replace(guard, "encoded_length(n) <= 7")
        predicate = """function fits(n: UInt[64]) -> Bool:
    return encoded_length(n) <= 7

"""
        nested = """function twice(x: UInt[64]) -> UInt[64]:
    return x + x

""" + length.replace("n * 2", "twice(n)")
        for code in (length + indirect, nested + indirect,
                     length + predicate + packet.replace(guard, "fits(n)"),
                     length + packet.replace(guard, "encoded_length(n + 1) <= 9"),
                     length + packet.replace(guard, "2 + encoded_length(n) <= 9"),
                     length + packet.replace("requires " + guard, 'if encoded_length(n) > 7:\n        return b""')):
            plan = plan_for(code, "--blob-bytes", "3")
            assert "at most 3 bytes" in plan and "may exceed" not in plan, plan
            run("start", source)

        # Exclude an endpoint of a numeric call inside a predicate.
        nonempty = predicate.replace("<= 7", "!= 1")
        plan = plan_for(length + nonempty + packet.replace(guard, "fits(n)"))
        assert "1 to 32 bytes" in plan, plan
        run("start", source)

        skipped = length.replace("return 1 + n * 2",
                                 "if n == 11 or n == 10:\n        return 7\n    return n // 3")
        plan = plan_for(skipped + indirect.replace("<= 7", "<= 3"))
        assert "at most 9 bytes" in plan, plan
        run("start", source)

        for body, expected in [
                ("if n > 3:\n        return 8\n    return n", "at most 3 bytes"),
                ("if n == 11:\n        return 7\n    return n * 2", "at most 11 bytes"),
                ("if n > 3:\n        return 0\n    return n", "at most 32 bytes"),
                ("if n > 3:\n        return encoded_length(n - 1)\n    return n", "at most 32 bytes"),
                ("requires n >= 2\n    return n * 2", "2 to 3 bytes"),
                ("assert n <= 3\n    return 1", "at most 3 bytes")]:
            code = length.replace("return 1 + n * 2", body) + indirect
            plan = plan_for(code)
            assert expected in plan, (body, plan)
            run("start", source)
        for mode in ("start", "start-jit"):
            for n, error in [(4, "E_PRECONDITION"), (2**64 - 1, "E_OVERFLOW")]:
                source.write_text(length + indirect.replace("pack(block, 3)", f"pack(block, {n})"))
                run(mode, "--blob-bytes", "3", source, error=error)

    check_arithmetic_guards()

    def check_bound_sources():
        length = """function encoded_length(n: UInt[64]) -> UInt[64]:
    return 1 + n * 2

"""
        packet = """function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires encoded_length(n) <= 7
    assert n >= 2
    return block.to_bytes(n)

val block = array.fill(65 as UInt[8], 32)
assert pack(block, 3).byte_length() == 3
"""
        upper = "upper bound from this condition:"
        lower = "lower bound from this condition:"
        formula = "calculation used by this condition:"
        for flags in ((), ("--optimize-data",)):
            report = plan_for(length + packet, "--blob-bytes", "2", *flags)
            assert report.count(upper) == report.count(formula) == 1 and lower not in report, report
            assert "main.lsyn:5:32" in report and "main.lsyn:2:14" in report, report
            assert "requires encoded_length(n) <= 7" in report and "return 1 + n * 2" in report, report
            certain = plan_for(length + packet, "--blob-bytes", "1", *flags)
            assert certain.count(lower) == 1 and "main.lsyn:6:14" in certain, certain
            assert upper not in certain and formula not in certain, certain
        for flags in ((), ("--blob-bytes", "3")):
            quiet = plan_for(length + packet, *flags)
            assert all(label not in quiet for label in (upper, lower, formula)), quiet

        helper = "function fits(n: UInt[64]) -> Bool:\n    return encoded_length(n) <= 7\n\n"
        wrapped = length + helper + packet.replace("encoded_length(n) <= 7", "fits(n)")
        report = plan_for(wrapped, "--blob-bytes", "2")
        assert upper in report and "main.lsyn:5:30" in report and "main.lsyn:2:14" in report, report
        branch = packet.replace("requires encoded_length(n) <= 7", 'if n > 3:\n        return b""')
        branch = branch.replace("to_bytes(n)", "to_bytes(n * 2)").replace("byte_length() == 3", "byte_length() == 6")
        report = plan_for(branch, "--blob-bytes", "5")
        assert upper in report and "if n > 3:" in report and "length computed here:" in report, report
        # Subtracting from a constant reverses the endpoints. Keep the
        # comparison in the caller and the formula in its imported module.
        source.with_name("sizes.lsyn").write_text("module sizes\npublic " + length)
        imported = "import sizes\n\n" + packet.replace("encoded_length", "sizes.encoded_length")
        imported = imported.replace("to_bytes(n)", "to_bytes(8 - n)").replace("byte_length() == 3", "byte_length() == 5")
        report = plan_for(imported, "--blob-bytes", "4")
        assert lower in report and upper not in report and "sizes.lsyn:3:14" in report, report
        assert "requires sizes.encoded_length(n) <= 7" in report, report
        run("start", source)

        # The array capacity, not the much looser contract, sets this maximum.
        capped = packet.replace("encoded_length(n) <= 7", "n <= 50")
        report = plan_for(capped, "--blob-bytes", "3")
        assert "2 to 32 bytes" in report and upper not in report, report

        # No unique comparison survives the merge. Cite only the predicate.
        alternatives = helper.replace("encoded_length(n) <= 7", "n == 3 or n == 7")
        report = plan_for(alternatives + packet.replace("encoded_length(n) <= 7", "fits(n)"),
                          "--blob-bytes", "5")
        assert upper in report and "requires fits(n)" in report and "n == 3 or n == 7" not in report, report

    check_bound_sources()

    def check_branch_sources():
        label = "branch with the highest estimated size:"
        length = """function encoded_length(n: UInt[64]) -> UInt[64]:
    if n == 11:
        return 7
    return 1 + n * 2

"""
        packet = """function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires encoded_length(n) <= 7
    return block.to_bytes(n)

val block = array.fill(65 as UInt[8], 32)
assert pack(block, 11).byte_length() == 11
"""
        for flags in ((), ("--optimize-data",)):
            report = plan_for(length + packet, "--blob-bytes", "3", *flags)
            assert "at most 11 bytes" in report and report.count(label) == 1, report
            assert "condition on this path:" in report and "if n == 11:" in report, report
            assert "main.lsyn:3:16" in report and "return 7" in report, report
            assert "return 1 + n * 2" not in report, report
            assert label not in plan_for(length + packet, "--blob-bytes", "11", *flags)
        run("start", source)
        # Another arm may supply a larger argument even with a smaller return.
        extra = length.replace("    return 1 +", "    if n == 17:\n        return 2\n    return 1 +")
        report = plan_for(extra + packet, "--blob-bytes", "10")
        assert "at most 17 bytes" in report and "return 2" in report and "return 7" not in report, report
        rejected = extra.replace("return 2", "return 8")
        report = plan_for(rejected + packet, "--blob-bytes", "10")
        assert "at most 11 bytes" in report and "return 7" in report and "return 8" not in report, report
        tighter = packet.replace("    return block", "    assert n <= 6\n    return block")
        report = plan_for(length + tighter.replace("11", "3"), "--blob-bytes", "4")
        assert "at most 3 bytes" in report and "may exceed" not in report and label not in report, report
        report = plan_for(length + tighter.replace("11", "3"), "--blob-bytes", "2")
        assert "assert n <= 6" in report and label not in report, report

        helper = """function size(flag: Bool) -> UInt[64]:
    if flag:
        return 3
    return 11

"""
        body = """function pack(borrow block: Array[UInt[8], 32], flag: Bool) -> Bytes:
    val n: UInt[64] = size(flag)
    return block.to_bytes(n)

val block = array.fill(65 as UInt[8], 32)
ignore pack(block, false)
"""
        for expr, limit, line in [("size(flag)", 5, "return 11"), ("size(flag) + 1", 6, "return 11"),
                                  ("20 - size(flag)", 12, "return 3")]:
            report = plan_for(helper + body.replace("size(flag)", expr), "--blob-bytes", str(limit))
            assert report.count(label) == 1 and line in report, report
            run("start", source)
        for limit in ("2", "11"):
            assert label not in plan_for(helper + body, "--blob-bytes", limit)
        tied = helper.replace("return 3", "return 11")
        assert label not in plan_for(tied + body, "--blob-bytes", "5")
        rounded = helper.replace("return 3", "return 10") + body.replace("size(flag)", "size(flag) // 2")
        assert label not in plan_for(rounded, "--blob-bytes", "4")
        tied_max = helper.replace("    return 11", "    if other:\n        return 11\n    return 11")
        tied_max = tied_max.replace("size(flag: Bool)", "size(flag: Bool, other: Bool)")
        tied_max += body.replace("size(flag)", "size(flag, flag)")
        report = plan_for(tied_max, "--blob-bytes", "5")
        assert "3 to 11 bytes" in report and label not in report, report
        for a, b, line in [(3, 11, 5), (11, 3, 3)]:
            local = body.replace("size(flag)", f"if flag:\n        {a}\n    else:\n        {b}")
            report = plan_for(local, "--blob-bytes", "5")
            assert label in report and f"main.lsyn:{line}:9" in report, report

    check_branch_sources()

    def check_disjoint_prefixes():
        condition = "n <= 3 or n == 11"
        helper = f"""function fits(n: UInt[64]) -> Bool:
    return {condition}

"""
        packet = """function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    requires fits(n)
    return block.to_bytes(n)

val block = array.fill(65 as UInt[8], 32)
ignore pack(block, 3)
"""
        for code in (helper + packet, packet.replace("fits(n)", condition)):
            plan = plan_for(code, "--blob-bytes", "3")
            assert "size ranges: 0..3 or 11 bytes" in plan and "may exceed" in plan, plan
            for check in ("n < 11", "n != 11", "n <= 6", "n + 1 <= 7"):
                filtered = code.replace("    return block", f"    assert {check}\n    return block")
                plan = plan_for(filtered, "--blob-bytes", "3", "--optimize-data")
                assert "at most 3 bytes" in plan and "exceed" not in plan and "size ranges:" not in plan, plan
                run("start", source)
            high = code.replace("    return block", "    assert n >= 4\n    return block")
            plan = plan_for(high.replace("pack(block, 3)", "pack(block, 11)"))
            assert "payload copied: 11 bytes" in plan, plan
            run("start-jit", source)

        for test, expr, expected in [
                ("fits(n + 1)", "n", "0..2 or 10"),
                ("fits(n)", "1 + n * 2", "1..7 or 23"),
                ("fits(n)", "12 - n", "1 or 9..12"),
                ("fits(n)", "n // 3", "0..1 or 3"),
                ("fits(n)\n    assert n != 1", "n", "0 or 2..3 or 11")]:
            code = packet.replace("fits(n)", test).replace("to_bytes(n)", f"to_bytes({expr})")
            plan = plan_for(helper + code)
            assert f"size ranges: {expected} bytes" in plan, plan

        # Out-of-capacity alternatives fail at runtime. They do not fill
        # the gap between the last successful prefix and the array capacity.
        outside = helper.replace("== 11", "== 40") + packet.replace("pack(block, 3)", "pack(block, 40)")
        plan = plan_for(outside, "--blob-bytes", "3")
        assert "at most 3 bytes" in plan and "may exceed" not in plan, plan
        for mode in ("start", "start-jit"):
            run(mode, source, error="E_INDEX")
        overflow = helper.replace(condition, "n == 0 or n == 18446744073709551615")
        code = packet.replace("to_bytes(n)", "to_bytes(n + 1)").replace("pack(block, 3)", "pack(block, 18446744073709551615)")
        assert "payload copied: 1 bytes" in plan_for(overflow + code)
        for mode in ("start", "start-jit"):
            run(mode, source, error="E_OVERFLOW")

        # A fifth disjoint part must widen, never discard a valid input.
        many = helper.replace(condition, "n == 1 or n == 4 or n == 7 or n == 10 or n == 13")
        for n in (1, 4, 7, 10, 13):
            plan = plan_for(many + packet.replace("pack(block, 3)", f"pack(block, {n})"))
            assert "1 to 13 bytes" in plan and "size ranges:" not in plan, plan
            run("start", source)

    check_disjoint_prefixes()

    def check_prefix_steps():
        helper = """function size(n: UInt[64]) -> UInt[64]:
    return 1 + 2 * n

"""
        packet = """function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    return block.to_bytes(size(n))

val block = array.fill(65 as UInt[8], 32)
ignore pack(block, 3)
"""
        for flags in ((), ("--optimize-data",)):
            for code in (helper + packet, packet.replace("size(n)", "1 + 2 * n")):
                plan = plan_for(code, "--blob-bytes", "31", *flags)
                assert "1 to 31 bytes on success | step: 2 bytes" in plan and "may exceed" not in plan, plan
                assert "may exceed --blob-bytes limit 30" in plan_for(code, "--blob-bytes", "30", *flags)
                run("start", source)
        for expr, bounds, step in [
                ("n + n", "at most 32", 2),
                ("30 - 4 * n", "2 to 30", 4),
                ("3 * n - 2", "1 to 31", 3),
                ("(3 + 8 * n) // 2", "1 to 29", 4),
                ("(3 + 8 * n) % 6", "1 to 5", 2),
                ("18446744073709551615 - 8 * n", "7 to 31", 8)]:
            plan = plan_for(helper.replace("1 + 2 * n", expr) + packet)
            assert f"{bounds} bytes on success | step: {step} bytes" in plan, (expr, plan)

        for check in ("n % 8 == 3", "aligned(n)"):
            pred = "function aligned(n: UInt[64]) -> Bool:\n    return n % 8 == 3\n\n"
            code = pred + packet.replace("    return block", f"    requires {check}\n    return block").replace("size(n)", "n")
            plan = plan_for(code)
            assert "3 to 27 bytes on success | step: 8 bytes" in plan, plan
            filtered = code.replace("    return block", "    assert n > 3 and n < 27\n    return block")
            plan = plan_for(filtered.replace("pack(block, 3)", "pack(block, 11)"))
            assert "11 to 19 bytes on success | step: 8 bytes" in plan, plan
            run("start-jit", source)

        # The exits have equal strides but different residues.
        branches = """function size(n: UInt[64]) -> UInt[64]:
    if n == 1:
        return 3
    return 7 + 8 * n

"""
        plan = plan_for(branches + packet)
        assert "3 to 31 bytes" in plan and "step: 4 bytes" in plan, plan
        mixed = branches.replace("return 3", "return 2")
        assert "step:" not in plan_for(mixed + packet)
        unreachable = helper.replace("    return 1", "    if 1 + 2 * n == 8:\n        return 32\n    return 1")
        plan = plan_for(unreachable + packet, "--blob-bytes", "31")
        assert "1 to 31 bytes" in plan and "may exceed" not in plan, plan

        # Clipping and unreachable alternatives must not remove runtime checks.
        for n, error in [(16, "E_INDEX"), (2**64 - 1, "E_OVERFLOW")]:
            source.write_text(helper + packet.replace("pack(block, 3)", f"pack(block, {n})"))
            for mode in ("start", "start-jit"):
                run(mode, source, error=error)

    check_prefix_steps()

    def check_shared_lengths():
        packet = """function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    return block.to_bytes(n + 2 * n)

val block = array.fill(65 as UInt[8], 32)
ignore pack(block, 3)
"""
        expr = "n + 2 * n"
        for formula, expected in [
                (expr, "at most 30 bytes on success | step: 3 bytes"),
                ("n * 2 + n", "at most 30 bytes on success | step: 3 bytes"),
                ("4 * n - n", "at most 30 bytes on success | step: 3 bytes"),
                ("4 * n - (n + 2)", "1 to 31 bytes on success | step: 3 bytes"),
                ("(n + 7) - 3 * n", "1 to 7 bytes on success | step: 2 bytes"),
                ("(2 * n + 1) * 2 + n", "2 to 32 bytes on success | step: 5 bytes"),
                ("n - n", "payload copied: 0 bytes")]:
            code = packet.replace(expr, formula)
            report = plan_for(code)
            assert expected in report, (formula, report)
            run("start", source)
        # Identical intervals do not establish that the arguments are equal.
        independent = packet.replace("n: UInt[64]", "n: UInt[64], m: UInt[64]").replace(expr, "m + 2 * n")
        independent = independent.replace("ignore pack(block, 3)", "assert pack(block, 15, 2).byte_length() == 32")
        report = plan_for(independent, "--blob-bytes", "30")
        assert "at most 32 bytes" in report and "may exceed" in report and "step:" not in report, report
        run("start", source)

        helper = "function size(n: UInt[64]) -> UInt[64]:\n    return n + 2 * n\n\n"
        for name in (expr, "size(n)"):
            code = packet.replace(expr, "n").replace("    return block", f"    requires {name} <= 17\n    return block")
            report = plan_for(helper + code, "--blob-bytes", "5")
            assert "at most 5 bytes" in report and "may exceed" not in report, report
            run("start", source)
        for guard, formula, arg, expected in [
                ("n >= 5 and n <= 8", "n % 7", 8, "0..1 or 5..6 bytes"),
                ("n <= 4", "(5 * n + 2) % 8", 4, "1..2 or 4 or 6..7 bytes"),
                ("n >= 18446744073709551613", "n % 7", 2**64 - 1, "0..1 or 6 bytes"),
                ("n % 8 == 3", "n % 4", 3, "payload copied: 3 bytes")]:
            code = packet.replace(expr, formula).replace("    return block", f"    requires {guard}\n    return block")
            report = plan_for(code.replace("pack(block, 3)", f"pack(block, {arg})"))
            assert expected in report, (formula, report)
            run("start", source)

        for formula, bounds, bad in [
                ("4 * n - (n + 2)", "1 to 3 bytes", 0),
                ("(n + 7) - 3 * n", "2 to 3 bytes", 4)]:
            guard = formula + (" <= 7" if bad == 0 else " <= 3")
            code = packet.replace(expr, "n").replace("    return block", f"    requires {guard}\n    return block")
            report = plan_for(code)
            assert bounds in report, report
            run("start", source)
            source.write_text(code.replace("pack(block, 3)", f"pack(block, {bad})"))
            for mode in ("start", "start-jit"):
                run(mode, source, error="E_OVERFLOW")

        # The sum of the coefficients overflows. Evaluating with n=0 must
        # succeed, while n=1 still fails at the original checked addition.
        large = packet.replace(expr, "n * 9223372036854775808 + n * 9223372036854775808")
        for mode in ("start", "start-jit"):
            plan_for(large.replace("pack(block, 3)", "pack(block, 0)"), "--optimize-data")
            run(mode, "--optimize-data", source)
            source.write_text(large.replace("pack(block, 3)", "pack(block, 1)"))
            run(mode, "--optimize-data", source, error="E_OVERFLOW")

    check_shared_lengths()

    def check_shared_length_calls():
        helper = """function payload(n: UInt[64]) -> UInt[64]:
    return 2 * n

"""
        packet = """function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    return block.to_bytes(n + payload(n))

val block = array.fill(65 as UInt[8], 32)
assert pack(block, 10).byte_length() == 30
"""
        variants = [
            "return 2 * n",
            "return n + n",
            "if n == 0:\n        return 2 * n\n    return n + n",
            "return if n < 8:\n        n + n\n    else:\n        2 * n",
        ]
        for body in variants:
            code = helper.replace("return 2 * n", body) + packet
            plan = plan_for(code, "--blob-bytes", "30")
            assert "at most 30 bytes on success | step: 3 bytes" in plan and "may exceed" not in plan, plan
            run("start", source)
        nested = """function size(n: UInt[64]) -> UInt[64]:
    return n + payload(n)

"""
        code = helper + nested + packet.replace("n + payload(n)", "1 + size(n)").replace("== 30", "== 31")
        plan = plan_for(code, "--optimize-data", "--blob-bytes", "31")
        assert "1 to 31 bytes on success | step: 3 bytes" in plan and "may exceed" not in plan, plan
        run("start-jit", source)
        # Rebind each formal to the matching operand. Caller and callee
        # register numbers can overlap without denoting the same value.
        scale = """function scale(k: UInt[64], value: UInt[64]) -> UInt[64]:
    return value * k

"""
        shifted = packet.replace("payload(n)", "scale(2, n + 1)").replace("== 30", "== 32")
        plan = plan_for(scale + shifted)
        assert "2 to 32 bytes on success | step: 3 bytes" in plan, plan
        run("start", source)
        separate = packet.replace("n: UInt[64]", "n: UInt[64], m: UInt[64]").replace("payload(n)", "payload(m)")
        separate = separate.replace("block, 10", "block, 2, 15").replace("== 30", "== 32")
        plan = plan_for(helper + separate, "--blob-bytes", "30")
        assert "may exceed" in plan and "step:" not in plan, plan
        run("start", source)

        for body in ("if n < 8:\n        return 2 * n\n    return n",
                     "return if n < 8:\n        2 * n\n    else:\n        n"):
            code = helper.replace("return 2 * n", body) + packet.replace("block, 10", "block, 16").replace("== 30", "== 32")
            plan = plan_for(code, "--blob-bytes", "30")
            assert "at most 32 bytes" in plan and "may exceed" in plan, plan
            run("start", source)

        # At a join, different roots invalidate the formula even when both
        # operands and both branch results have equal bounds.
        source.with_name("widths.lsyn").write_text("""module widths
public function width(a: UInt[64], b: UInt[64], flag: Bool) -> UInt[64]:
    return if flag:
        2 * a
    else:
        2 * b
""")
        report = plan_for("""import widths
function pack(borrow block: Array[UInt[8], 32], n: UInt[64], m: UInt[64], flag: Bool) -> Bytes:
    requires n <= 16 and m <= 16
    return block.to_bytes(n + widths.width(n, m, flag))

val block = array.fill(65 as UInt[8], 32)
assert pack(block, 2, 15, false).byte_length() == 32
assert pack(block, 2, 15, true).byte_length() == 6
""", "--blob-bytes", "30")
        assert "at most 32 bytes" in report and "may exceed" in report and "step:" not in report, report
        run("start", source)
        run("start-jit", source)

        guard = "n + payload(n) <= 17"
        fits = f"function fits(n: UInt[64]) -> Bool:\n    return {guard}\n\n"
        for condition in (guard, "size(n) <= 17", "fits(n)"):
            code = packet.replace("n + payload(n)", "n").replace("    return block", f"    requires {condition}\n    return block")
            code = code.replace("block, 10", "block, 5").replace("== 30", "== 5")
            report = plan_for(helper + nested + fits + code, "--blob-bytes", "5")
            assert "at most 5 bytes" in report and "may exceed" not in report, report
            run("start", source)
        recursive = helper.replace("return 2 * n", "if n == 0:\n        return 0\n    return payload(n - 1) + 2")
        assert "at most 32 bytes" in plan_for(recursive + packet)
        run("start", source)
        for mode in ("start", "start-jit"):
            source.write_text(helper + packet.replace("block, 10", "block, 18446744073709551615"))
            run(mode, "--optimize-data", source, error="E_OVERFLOW")

    check_shared_length_calls()

    def check_subtracted_lengths():
        def sample(formula, expr, n, result, guard=""):
            return f"""function size(n: UInt[64]) -> UInt[64]:
    return {formula}

function pack(borrow block: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    {guard}
    return block.to_bytes({expr})

val block = array.fill(65 as UInt[8], 32)
assert pack(block, {n}).byte_length() == {result}
"""

        for formula, expr, n, result, expected in [
                ("2 * n - 1", "n + size(n)", 11, 32, "2 to 32 bytes on success | step: 3 bytes"),
                ("n - 7", "n + size(n)", 7, 7, "7 to 31 bytes on success | step: 2 bytes"),
                ("32 - n", "n + size(n)", 15, 32, "payload copied: 32 bytes"),
                ("32 - n", "size(n) - n", 15, 2, "at most 32 bytes on success | step: 2 bytes"),
                ("32 - n", "size(size(n)) + n", 12, 24, "at most 32 bytes on success | step: 2 bytes"),
                ("n - 1", "n + 2 * size(n)", 8, 22, "1 to 31 bytes on success | step: 3 bytes")]:
            code = sample(formula, expr, n, result)
            report = plan_for(code)
            assert expected in report, (formula, expr, report)
            run("start", source)
        for formula, guard, n, expected in [
                ("32 - n", "size(n) - n <= 6", 15, "13 to 16 bytes"),
                ("n - 7", "n + size(n) <= 13", 8, "7 to 10 bytes"),
                ("2 * n - 1", "n + size(n) <= 32", 10, "1 to 11 bytes")]:
            report = plan_for(sample(formula, "n", n, n, "requires " + guard))
            assert expected in report, (formula, guard, report)
            run("start-jit", source)

        # n + (n-1) fits at 2**63 even though 2*n would overflow.
        high = sample("n - 1", "n - 9223372036854775807", 2**63, 1,
                      "requires n + size(n) == 18446744073709551615")
        plan = plan_for(high, "--optimize-data")
        assert "payload copied: 1 bytes" in plan, plan
        for mode in ("start", "start-jit"):
            source.write_text(high)
            run(mode, "--optimize-data", source)
            for code in (sample("32 - n", "n + size(n)", 33, 32),
                         sample("n - 7", "n + size(n)", 4, 1),
                         sample("2 * n - 1", "size(n) - n", 2**63, 0)):
                source.write_text(code)
                run(mode, "--optimize-data", source, error="E_OVERFLOW")

    check_subtracted_lengths()
    # Path-specific prefix bounds are per execution. Joining branches must
    # preserve both outcomes, even if the first edge carries a constant.
    branches = """function write(borrow a: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    if n > 6:
        return b""
    return a.to_bytes(n * 2 + 1)

function other(borrow a: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    if n < 4:
        return a.to_bytes(4 - n)
    if n == 4:
        return a.to_bytes(n)
    return a.to_bytes(n)

function choose(borrow a: Array[UInt[8], 32], flag: Bool) -> Bytes:
    val n: UInt[64] = if flag:
        2
    else:
        5
    return a.to_bytes(n + 1)

val a = array.fill(0 as UInt[8], 32)
assert write(a, 6).byte_length() == 13
assert other(a, 3).byte_length() == 1
assert other(a, 4).byte_length() == 4
assert other(a, 5).byte_length() == 5
assert choose(a, false).byte_length() == 6
assert choose(a, true).byte_length() == 3
"""
    report = plan_for(branches, "--blob-bytes", "4")
    for row in ("1 to 13 bytes on success", "1 to 4 bytes on success", "payload copied: 4 bytes",
                "5 to 32 bytes on success", "needs at least 5 bytes, limit 4", "3 to 6 bytes on success"):
        assert row in report, report
    assert report.count("may exceed --blob-bytes") == 2, report
    for report in profiles():
        assert "9 bytes | calls 2 | max 6" in report and "13 bytes | calls 1" in report, report

    bounded_loop = """function probe(borrow a: Array[UInt[8], 32], n: UInt[64]) -> UInt[64]:
    requires n <= 8
    var i: UInt[64] = 0
    var total: UInt[64] = 0
    while i < n:
        total += a.to_bytes(i + 1).byte_length()
        i += 1
    return total + a.to_bytes(n).byte_length()

val a = array.fill(0 as UInt[8], 32)
assert probe(a, 8) == 44
"""
    report = plan_for(bounded_loop, "--blob-bytes", "8")
    assert "1 to 8 bytes on success" in report and "at most 8 bytes on success" in report, report
    assert "exceed" not in report and "payload copied:" not in report, report
    for report in profiles():
        assert "36 bytes | calls 8 | max 8" in report, report

    report = plan_for("""val block = array.fill(0 as UInt[8], 32)
val count = (block.length() - 2) // 3
val x = block.to_bytes(count)
assert x.byte_length() == 10
""")
    assert "payload copied: 10 bytes" in report and "List 0, Text/Bytes 10" in report, report
    for report in profiles():
        assert "peak live: List 0, Text/Bytes 10" in report, report

    for test, expr, expected in [
            ("n <= 32", "n", "E_INDEX if reached: prefix length at least 33 exceeds array length 32"),
            ("5 <= n", "n & 3", "at most 3 bytes on success"),
            ("n >= 100", "(n % 10) // 2", "at most 4 bytes on success"),
            ("n != 5", "n", "payload copied: 5 bytes"),
            ("n == 0", "n - 1", "at most 32 bytes on success"),
            ("n > 18446744073709551614", "n + 1", "1 to 32 bytes on success"),
            ("n < 18446744073709551615", "n", "prefix length 18446744073709551615 exceeds")]:
        report = plan_for(f"""function prefix(borrow a: Array[UInt[8], 32], n: UInt[64]) -> Bytes:
    if {test}:
        return b""
    return a.to_bytes({expr})

val a = array.fill(0 as UInt[8], 32)
ignore prefix(a, 3)
""")
        assert expected in report, (test, report)

    joined = plan_for("""val a = array.fill(65 as UInt[8], 7)
val n: Float[32] = 3.5
val packet = b"".join([a.to_bytes(a.length()), n.to_le_bytes(), a.to_bytes()])
assert packet.byte_length() == 18
""")
    assert joined.count("payload copied: 7 bytes") == 2 and "payload copied: 18 bytes" in joined, joined
    assert "payload copied: 4 bytes" in joined, joined
    empty = plan_for("""var block = array.fill(0 as UInt[8], 256)
block[0] = 79
val saved = block.to_bytes(1)
block[0] = 0
assert saved == b"O"
assert block.to_bytes(0) == b""
""")
    assert "payload copied: 0 bytes" in empty and "entry peak live if completed: List 0, Text/Bytes 1" in empty, empty
    for report in profiles():
        assert "Text/Bytes 1, Int 0" in report, report
    encoding = """var output = b""
for i in range(4):
    val n: UInt[13] = 100
    output = output + n.to_be_bytes()
assert output.byte_length() == 8
"""
    limited = plan_for(encoding, "--blob-bytes", "4")
    assert "iteration 3 | needs 6 bytes, limit 4 | iteration start 4 bytes | this operation adds 2 bytes" in limited, limited
    assert limited.count("iteration start") == 1, limited
    assert "range payload copied: 8 bytes | 4 iterations | last output 2 bytes" in limited, limited
    reserved = plan_for(encoding, "--optimize-data")
    assert "range payload copied: 20 bytes" in reserved and "exclusive reserve: 8 bytes copied" in reserved, reserved
    actual = run("start-jit", "--data-cost", "--optimize-data", source)[1]
    assert "payload copied: 8 bytes | shared 12 bytes" in actual, actual

    source.write_text("""val block = array.fill(65 as UInt[8], 41)
assert block.to_bytes(3) == b"AAA"
val n: UInt[16] = 257
assert n.to_be_bytes() == n.to_le_bytes()
""")
    for report in profiles():
        for label, count in (("from array", 3), ("big endian", 2), ("little endian", 2)):
            assert f"Bytes {label} (output) | {count} bytes | calls 1" in report, report

    for program, line in [(parameters, 7), (indirect, 8), (forwarded, 13), (indirect_relay, 14)]:
        source.write_text(program)
        for report in profiles():
            assert "list work: 608" in report and report.count("inside:") == 2, report
            assert report.count("main.lsyn:2:5") == 2 and report.count("argument 2") == 2, report
            for cost, number in [(232, line), (112, line - 1)]:
                row = report.split(f"append (detach nonlocal) | {cost} bytes | calls 1", 1)[1]
                assert f"main.lsyn:{number}:1" in row.split("inside:", 1)[0], report

    # Both charges reach the same append, but through distinct inputs.
    nested = named.replace("var small", """function pair(inout first: List[Int], inout second: List[Int]):
    both(inout second, inout first)

var small""").replace("both(b = inout large, a = inout small)", "pair(inout large, inout small)")
    for program, line, small, large in [(named, 10, 33, 16), (indirect_lists, 11, 13, 26), (nested, 13, 25, 12)]:
        source.write_text(program)
        for report in profiles():
            assert "list work: 608" in report and report.count("inside:") == 2, report
            for cost, col in [(232, large), (112, small)]:
                row = report.split(f"append (detach nonlocal) | {cost} bytes | calls 1", 1)[1]
                assert f"main.lsyn:{line}:{col}" in row.split("inside:", 1)[0], report

    source.write_text(replaced)
    for report in profiles():
        assert "append (detach nonlocal) | 224 bytes | calls 2" in report, report
        assert "main.lsyn:6:5" in report and report.count("inside:") == 1, report

    source.write_text(chain)
    for report in profiles():
        for cost, call in [(112, "    step4("), (232, "both(")]:
            number = next(i for i, s in enumerate(chain.splitlines(), 1) if s.startswith(call))
            row = report.split(f"append (detach nonlocal) | {cost} bytes | calls 1", 1)[1]
            assert f"main.lsyn:{number}:" in row.split("inside:", 1)[0], report

    # Profiled executables carry the same explanations without a work limit
    # or access to the original source. Both modes can occur at one site.
    for example, labels in [
        ("data_cost.lsyn", ("previous value used here", "save length()", ":7:12")),
        ("data_cost_branch.lsyn", ("previous value may be used here", "parameter used here")),
        ("data_cost_owner.lsyn", ("returned list retains the argument here", owner)),
        ("data_cost_modes.lsyn", (possible, yes, received, returned, "append (detach shared) | 304 bytes | calls 2",
                                  "append (detach nonlocal) | 152 bytes | calls 1",
                                  "append (reuse) | 40 bytes | calls 1", "list work: 2336")),
    ]:
        source.write_text(lesson.with_name(example).read_text())
        for report in profiles():
            for label in labels:
                assert report.count(label) == 1, (label, report)
            if example == "data_cost_modes.lsyn":
                assert report.index("append (detach shared)") < report.index(possible) < report.index(
                    "append (detach nonlocal)"), report
                assert report.index("append (detach nonlocal)") < report.index(received) < report.index(
                    returned) < report.index("append (reuse)"), report
                assert report.count("main.lsyn:14:5") == 3, report

    modes = lesson.with_name("data_cost_modes.lsyn").read_text()
    for mutation, operation in [("items.insert(0, 3)", "insert"), ("ignore items.remove_at(1)", "remove"),
                                ("items[0] = 3", "index update"), ("items = items + [3]", "list concat")]:
        source.write_text(modes.replace("items.append(3)", mutation))
        for report in profiles():
            assert report.count(yes) == 1, report
            assert operation + " (detach shared)" in report and operation + " (detach nonlocal)" in report, report

    # A loop may reuse the detached result or receive a different nonlocal
    # value over the backedge. Do not attribute both calls to the first one.
    repeated = """function make() -> List[Int]:
    return [1, 2]

var a = make()
for i in range(0, 3):
    a.append(3)
"""
    source.write_text(repeated + "assert a.length() == 5\n")
    for report in profiles():
        assert report.count(received) == 1 and ":4:9" in report and ":2:5" in report, report
        assert "append (reuse) | 80 bytes | calls 2" in report, report
    source.write_text(repeated + "    a = make()\nassert a.length() == 2\n")
    assert received not in run("check", "--data-cost", source)[1]
    for report in profiles():
        assert "append (detach nonlocal) | 456 bytes | calls 3" in report, report
        assert received not in report and returned not in report, report

    # A returned list already written in this context is local for COW.
    source.write_text(modes.replace("    return [1, 2]", "    var xs = [1]\n    xs.append(2)\n    return xs"))
    for report in profiles():
        assert "append (detach shared) | 456 bytes | calls 3" in report and "detach nonlocal" not in report, report
        assert received not in report and returned not in report, report

    source.write_text(calls.read_text())
    reference = run("start-jit", "--data-cost", source)[1]
    expected = [line.replace("JIT totals", "AOT totals") for line in reference.splitlines()
                if not line.startswith("   |")]
    for flags in ([], ["-O0", "--steps", "10000", "--wall-ms", "10000"]):
        run("build", "--data-cost", *flags, source, app)
        source.rename(root / "hidden")
        out, report = execute(app)
        assert not out and report.splitlines() == expected, report
        (root / "hidden").rename(source)

    run("build", "--data-cost", "--list-work-bytes", "224", source, app)
    out, err = execute(app, status=1)
    assert not out and "Data cost (partial) | AOT totals" in err and "list work: 224" in err, err
    assert "error[E_LIMIT]" in err and "called from:" in err and "main.lsyn:4:13" in err, err
    assert err.count("append (reuse) | 80 bytes | calls 2") == 2, err

    source.write_text("""@entry
function selected(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    stdout.write_line(args[0] + "!")?
    return Ok(ExitStatus(7))
""")
    run("build", "--data-cost", source, app)
    out, report = execute(app, "я", status=7)
    assert out == "я!\n" and "Text concat (output) | 3 bytes | calls 1" in report, (out, report)
    run("build", source, app)
    assert execute(app, "я", status=7) == ("я!\n", "")
    assert b"syntrel_profile_cost" not in app.read_bytes()

    source.write_text('var a = [1]\n' + 'a.append(1)\n' * 24)
    run("build", "--data-cost", source, app)
    _, report = execute(app)
    assert "showing 10 of 25" in report and report.count("  at: ") == 10, report
    assert "without a completed site" not in report, report

    # Six buffers of 1, 2, 4, 8, 16, 32 slots. Some growth occurs below the top ten.
    totals = "measured List | sites 25 | slot buffers 6 | reserved 504 bytes | old slots copied 248 bytes"
    for received in (report, run("start-jit", "--data-cost", source)[1]):
        assert totals in received and "measured Text/Bytes" not in received, received
    source.write_text('var a = "x"\n' + 'a = a + "x"\n' * 12 + 'assert a.byte_length() == 13\n')
    run("build", "--data-cost", source, app)
    _, report = execute(app)
    for received in (report, run("start-jit", "--data-cost", source)[1]):
        assert "showing 10 of 12" in received and "measured List" not in received, received
        assert "measured Text/Bytes | sites 12 | copied 90 bytes | shared 0 bytes" in received, received

    # Move a callee or condition while keeping the update's offset unchanged.
    for example, limit, positions, label, moved, line in [
        ("data_cost_branch.lsyn", "152", ("9:16", "7:5"), "parameter used here", "    return ", "2:12"),
        ("data_cost_owner.lsyn", "430", ("6:13", "9:5"), "another list retains this value here", "    return ", "2:12"),
        ("data_cost_condition.lsyn", "472", ("7:19", "10:5"), possible, "    if remember:", "5:5"),
        ("data_cost_owner.lsyn", None, ("6:13", "9:5"), owner, "    return ", "2:12"),
        ("data_cost_branch.lsyn", None, ("9:16", "7:5"), "parameter used here", "    return ", "2:12"),
        ("data_cost_modes.lsyn", None, ("7:17", "14:5"), returned, "    return ", "2:5"),
        ("data_cost_modes.lsyn", "584", ("7:17", "14:5"), returned, "    return ", "2:5"),
        ("data_cost_parameter.lsyn", "400", ("2:5", "1:1"), "argument passed here", "add(5,", "7:1"),
        ("data_cost_forward.lsyn", None, ("2:5", "1:1"), "232 bytes | calls 1", "push(5,", "13:1"),
        ("data_cost_forward.lsyn", "400", ("2:5", "1:1"), "argument passed here", "push(5,", "13:1"),
        ("data_cost_arguments.lsyn", "400", ("2:5", "1:1"), "argument passed here", "b = inout", "10:16"),
        ("data_cost_arguments.lsyn", "400", ("2:5", "6:5", "10:1"), "Data cost (partial)", "b = inout", "10:16"),
        ("data_cost_arguments.lsyn", None, ("2:5", "1:1"), "232 bytes | calls 1", "b = inout", "10:16"),
        ("index_argument.lsyn", None, ("2:19", "8:8"), "index passed here", "column = 1", "8:36"),
        ("index_calculation.lsyn", None, ("4:19", "7:8"), "index computed here", "    val pos", "2:17"),
        ("index_branch.lsyn", None, ("7:15", "9:8"), "index computed here", "    val pos", "2:17"),
        ("index_caller.lsyn", None, ("2:17", "13:42"), "index computed here", "    val pos", "8:17"),
    ]:
        branch = lesson.with_name(example).read_text()
        if example == "index_argument.lsyn":
            branch = branch.replace("column = 0", "column = 1")
        if example == "index_caller.lsyn":
            branch = branch.replace("next_cell(0, true)", "next_cell(0, false)").replace("    var row", "\n    var row")
        if example == "index_branch.lsyn":
            branch = branch.replace("lookup(0, true)", "lookup(0, false)").replace("    return", "\n    return")
        if example == "index_calculation.lsyn":
            branch = branch.replace("rows, 0, 0", "rows, 1, 0").replace("    return", "\n    return")
        if example == "data_cost_condition.lsyn":
            branch = branch.replace("if remember:\n", "if remember:\n\n")
        if example == "data_cost_parameter.lsyn":
            branch = branch.replace("\n\n", "\n", 1).replace("assert small", "\nassert small")
            line = "6:1"
        row, column = line.split(":")
        source.write_text(branch)
        options = ["--list-work-bytes", limit] if limit else ["--data-cost"]
        if label == "Data cost (partial)":
            options.append("--data-cost")
        with subprocess.Popen([cli, "build", *options, "--session", source, app],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as session:
            try:
                for i in range(3):
                    if i:
                        if i == 1:
                            base = branch if example == "data_cost_forward.lsyn" else branch.replace("\n\n", "\n", 1)
                            if example == "index_argument.lsyn":
                                source.write_text(branch.replace(moved, "\n" + " " * 26 + moved))
                            elif example == "index_caller.lsyn":
                                # Only the producer moves, not the argument or the failing access.
                                source.write_text(branch.replace("\n\n    var row", "\n    var row").replace(moved, "\n" + moved))
                            elif example == "data_cost_arguments.lsyn":
                                # Only the argument moves. The enclosing call stays on line 10.
                                source.write_text(branch.replace(moved, "\n     " + moved, 1))
                            else:
                                source.write_text(base.replace(moved, "\n" + moved, 1))
                        session.stdin.write("\n")
                        session.stdin.flush()
                    log = []
                    for line in session.stdout:
                        log.append(line)
                        assert "error[" not in line, log
                        if line.startswith("OK:"):
                            break
                    assert log and log[-1].startswith("OK:"), log
                    if i == 2:
                        assert "AOT object reused" in "".join(log), log
                        source.unlink()
                    _, report = execute(app, status=1 if limit or example.startswith("index_") else 0)
                    assert all("main.lsyn:" + loc in report for loc in positions), report
                    assert f"main.lsyn:{int(row) + int(i > 0)}:{column}" in report, report
                    assert report.count(label) == 1, report
            finally:
                session.stdin.write(":quit\n")
                session.stdin.flush()
                session.wait(timeout=15)
            assert session.returncode == 0

    # A cached body must still get new source coordinates from the rebuilt wrapper.
    source.write_text(calls.read_text())
    with subprocess.Popen([cli, "build", "--data-cost", "--session", source, app],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as session:
        try:
            for i in range(3):
                if i:
                    if i == 2:
                        source.write_text("\n" + source.read_text())
                    session.stdin.write("\n")
                    session.stdin.flush()
                log = []
                for line in session.stdout:
                    log.append(line)
                    assert "error[" not in line, log
                    if line.startswith("OK:"):
                        break
                assert log and log[-1].startswith("OK:"), log
                if i == 1:
                    assert "AOT object reused" in "".join(log), log
                _, report = execute(app)
                assert "append (reuse) | 480 bytes" in report and "inside: <std.list>" in report, report
                assert f"main.lsyn:{5 if i == 2 else 4}:13" in report, report
        finally:
            session.stdin.write(":quit\n")
            session.stdin.flush()
            session.wait(timeout=15)
        assert session.returncode == 0
