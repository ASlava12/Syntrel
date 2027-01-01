"""Bounded dynamic call sites in the interpreter, JIT, REPL and executable."""
from pathlib import Path
import json
import re
import subprocess
import sys
import tempfile

cli = sys.argv[1]
direct = '''function divide(value: Int[32]) -> Int[32]:
    return 42 // value

function compute(value: Int[32]) -> Int[32]:
    return divide(value) + 1

@entry
function main() -> ExitStatus:
    ignore compute(0)
    return ExitStatus(0)
'''
indirect = direct.replace('compute(value:', 'compute(f: (Int[32]) -> Int[32] effects [], value:').replace(
    'return divide(value)', 'return f(value)').replace('compute(0)', 'compute(divide, 0)')
recursive = '''function recurse(n: Int[32]) -> Int[32]:
    if n == 0:
        return 1 // n
    return recurse(n - 1) + 1

@entry
function main() -> ExitStatus:
    ignore recurse(48)
    return ExitStatus(0)
'''
task = direct.replace('    ignore compute(0)', '''    val (a, b) = with val group = tasks.scope(deterministic = true):
        val first = group.spawn(() => compute(0))
        val second = group.spawn(() => divide(0))
        (group.join(first), group.join(second))''')
cursor = '''function walk() -> Int:
    val max: UInt[64] = 18446744073709551615
    for (i, c) in enumerate("xy", max).iter():
        ignore i
    return 1

@entry
function main() -> ExitStatus:
    ignore walk()
    return ExitStatus(0)
'''


def verify(command, expected, code="E_DIVIDE_ZERO", truncated=False):
    p = subprocess.run(command, input="", text=True, capture_output=True, timeout=15)
    sites = re.findall(r"^  (?:(?:here|called from[^:]*): |at ).*:(\d+:\d+)$", p.stderr, re.M)
    if (p.returncode != 1 or p.stdout or f"error[{code}]" not in p.stderr or sites != expected
            or p.stderr.count("older calls omitted") != int(truncated) or "<core:" in p.stderr):
        raise AssertionError((command, expected, p.returncode, p.stdout, p.stderr))
    return p.stderr


def modes(program, expected, code="E_DIVIDE_ZERO", *, trace=True, truncated=False, steps=None):
    source.write_text(program)
    options = ["--trace"] if trace else []
    if steps:
        options += ["--steps", str(steps)]
    for mode in ("start", "start-jit"):
        verify([cli, mode, *options, source], expected, code, truncated)
    subprocess.run([cli, "build", *options, source, app], check=True, timeout=25)
    verify([app], expected, code, truncated)


bounds_tasks = """function change(pos: Int) -> Int:
    var a = [1, 2]
    a.insert(pos, 5)
    return a[0]

function remove(pos: Int) -> Int:
    var b = [3]
    return b.remove_at(pos)

function test() -> Int:
    effects [suspend]
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => change(8))
        val second = group.spawn(() => remove(9))
        (group.join(first), group.join(second))
    return a + b

ignore test()
"""


def check_bounds(program, sites, detail, flags=(), origin=None, computed=None):
    source.write_text(program)
    expected = sites if "--trace" in flags or "--data-cost" in flags else sites[:1]
    reference = verify([cli, "start", *flags, source], expected, "E_INDEX")
    def message(report):
        return next(line for line in report.splitlines() if line.startswith("error[E_INDEX]"))
    def check_origin(report):
        if computed is not None or origin is not None:
            calculations = re.findall(r"^  index computed here: .*:(\d+:\d+)$", report, re.M)
            assert calculations == ([computed] if computed else []), report
        if origin is not None:
            found = re.findall(r"^  index passed here: .*:(\d+:\d+)$", report, re.M)
            assert found == ([origin] if origin else []), report
    check_origin(reference)
    assert detail in message(reference), reference
    build_flags = ["-O0"] if "--steps" in flags else []
    subprocess.run([cli, "build", *build_flags, *flags, source, app], check=True, timeout=30)
    for command in [[cli, "start-jit", *flags, source], *([[app]] * 4)]:
        report = verify(command, expected, "E_INDEX")
        check_origin(report)
        assert message(report) == message(reference) and report.count(detail) == 1, report
    return message(reference)


def trace_session(level):
    source.write_text(direct)
    clean = root / "clean"
    expected = {}
    for enabled in (False, True):
        flags = ["--trace"] if enabled else []
        subprocess.run([cli, "build", level, *flags, source, clean], check=True, timeout=30)
        sites = ["2:15", "5:12", "9:12"] if enabled else ["2:15"]
        expected[enabled] = (sites, verify([clean], sites))
    with subprocess.Popen([cli, "build", level, "--session", source, app],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True) as proc:
        try:
            request = 0
            for command, enabled, generated in (
                    (None, False, 3), (":trace on", True, 3), (":trace on", True, 0),
                    (":trace invalid", True, None), ("", True, 0),
                    (":trace off", False, 3), ("", False, 0)):
                if generated is not None:
                    request += 1
                proc.stdin.write(("" if command is None else command+"\n")+":resources\n")
                proc.stdin.flush()
                rows = []
                for line in proc.stdout:
                    if line.startswith("{"):
                        info = json.loads(line)
                        break
                    rows.append(line)
                else:
                    raise AssertionError(rows)
                report = "".join(rows)
                if info["requests"] != request or not info["ok"]:
                    raise AssertionError((report, info))
                if generated is None:
                    if "error[E_ARGUMENT]" not in report or "AOT object" in report:
                        raise AssertionError(report)
                elif (f"functions: {3-generated} reused, {generated} generated" not in report or
                      (request > 1 and "3 reused, 0 checked" not in report)):
                    raise AssertionError(report)
                sites, diagnostic = expected[enabled]
                if verify([app], sites) != diagnostic:
                    raise AssertionError((level, command, "clean and incremental diagnostics differ"))
            proc.communicate(":quit\n", timeout=10)
            if proc.returncode != 1:  # Invalid command is remembered until exit.
                raise AssertionError(proc.returncode)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    source, app = root / "example.lsyn", root / "app"
    for level in ("-O0", "-O2"):
        trace_session(level)
    example = Path(__file__).resolve().parents[2] / "docs/tutorial/examples/index_argument.lsyn"
    end = example.with_name("index_length.lsyn").read_text().replace("count - 1", "count")
    hint = ". Indices start at 0. The last valid index is "
    for flags in ([], ["--trace"], ["--data-cost"]):
        check_bounds(end, ["5:17", "7:8"], "(index 3, length 3)" + hint + "2.", flags, "", "2:17")
    for value, method, size, unit in (('"я🌱"', "scalar_length", 2, " Unicode scalars"),
                                      ('b"abc"', "byte_length", 3, ""),
                                      ("array.fill(1, 2)", "length", 2, "")):
        check_bounds(f"val data = {value}\nval pos = data.{method}()\nignore data[pos]\n",
                     ["3:12"], f"(index {size}, length {size}{unit})" + hint + f"{size-1}.",
                     origin="", computed="2:11")
    empty = "var a: List[Int] = []\n"
    check_bounds(empty + "ignore a[0]\n", ["2:9"], "(index 0, length 0). The sequence is empty. No index is valid.")
    assert check_bounds(empty + "a.insert(1, 2)\n", ["2:1"], "insertion allows 0 through 0)").endswith(")")
    for pos in (-3, 4, 2**64 + 3):
        assert check_bounds(f"val a = [1, 2, 3]\nignore a[{pos}]\n", ["2:9"],
                            f"(index {pos}, length 3)").endswith(")")
    source.write_text(empty + "a.insert(a.length(), 1)\na.insert(a.length(), 2)\nassert a == [1, 2]\n")
    subprocess.run([cli, "build", source, app], check=True, timeout=30)
    for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
        subprocess.run(command, check=True, timeout=30)
    # The native checked address must report the original input and
    # CheckIndex site, even when the subsequent load reuses that address.
    update = """function change(inout n: Int):
    n += 1

function trial(i: Int):
    var xs = [4, 5]
    change(inout xs[i])

trial(-1)
"""
    check_bounds(update, ["6:20"], "(index -1, length 2)", origin="8:7")
    check_bounds(update.replace("trial(-1)", "trial(5)"), ["6:20", "8:1"], "(index 5, length 2)",
                 ["--trace", "--steps", "10000"], origin="8:7")
    column = example.read_text().replace("column = 0", "column = 1")
    # Identical row and column values cannot be distinguished by comparing values.
    for flags in ([], ["--trace"], ["--data-cost"], ["--trace", "--steps", "10000"]):
        check_bounds(column, ["2:19", "5:12", "8:8"], "(index 1, length 1)", flags, "8:36")
    check_bounds(column.replace("row = 1", "row = 2"), ["2:16"], "(index 2, length 2)", origin="8:24")
    check_bounds(column.replace("[c]", "[c + 1]"), ["2:19"], "(index 2, length 1)", origin="", computed="2:22")
    calculation = example.with_name("index_calculation.lsyn").read_text().replace("rows, 0, 0", "rows, 1, 0")
    for flags in ([], ["--trace"], ["--data-cost"], ["--trace", "--steps", "10000"]):
        check_bounds(calculation, ["3:19", "6:8"], "(index 1, length 1)", flags, "", "2:17")
    check_bounds(calculation.replace("c + 1", "c - 1"), ["3:19"], "(index -1, length 1)",
                 origin="", computed="2:17")
    check_bounds(calculation.replace("c + 1", "(c + 1) * 2"), ["3:19"], "(index 2, length 1)",
                 origin="", computed="2:23")
    check_bounds(calculation.replace("c + 1", "1"), ["3:19"], "(index 1, length 1)", origin="")
    check_bounds(column.replace("row, column)", "row, column + 1)"), ["2:19"],
                 "(index 2, length 1)", origin="5:37")
    indirect_index = column.replace("assert read_cell(row = 1, column = 1, data = rows)",
        "val apply: (Int, Int, List[List[Int]]) -> Int effects [] = read_cell\nassert apply(1, 1, rows)")
    check_bounds(indirect_index, ["2:19", "5:12", "9:8"], "(index 1, length 1)", ["--trace"], "9:14")

    caller = example.with_name("index_caller.lsyn").read_text().replace("next_cell(0, true)", "next_cell(0, false)")
    for flags in ([], ["--trace"], ["--data-cost"], ["--trace", "--steps", "10000"]):
        check_bounds(caller, ["2:17", "5:12", "12:12", "14:8"], "(index 1, length 1)", flags, "12:42", "8:17")
    # Equal computed values, distinct definitions and an indirect call.
    two_inputs = """function at(rows: List[List[Int]], r: Int, c: Int) -> Int:
    return rows[r][c]

function lookup(n: Int) -> Int:
    val row = n + 1
    val column = n + 1
    val apply: (List[List[Int]], Int, Int) -> Int effects [] = at
    return apply([[1, 2], [3]], row, column)

ignore lookup(0)
"""
    check_bounds(two_inputs, ["2:19"], "(index 1, length 1)", origin="8:38", computed="6:20")
    ambiguous = caller.replace("val pos", "var pos").replace("row = [1, 2]", "pos = c + 2")
    check_bounds(ambiguous, ["2:17"], "(index 1, length 1)", origin="12:42")
    local = caller.replace(
        "    if long_row:\n        row = [1, 2]\n", "")
    check_bounds(local, ["2:17"], "(index 1, length 1)", origin="10:42", computed="8:17")

    branch = example.with_name("index_branch.lsyn").read_text().replace("lookup(0, true)", "lookup(0, false)")
    for flags in ([], ["--trace"], ["--data-cost"], ["--trace", "--steps", "10000"]):
        check_bounds(branch, ["6:15", "8:8"], "(index 1, length 1)", flags, "", "2:17")
    parameter = branch.replace("c + 1", "c").replace("lookup(0, false)", "lookup(1, false)")
    check_bounds(parameter, ["6:15"], "(index 1, length 1)", origin="8:15")
    forwarded = ("function at(items: List[Int], pos: Int) -> Int:\n    return items[pos]\n\n"
                 + parameter.replace("return row[pos]", "return at(row, pos)"))
    check_bounds(forwarded, ["2:17", "9:12", "11:8"], "(index 1, length 1)", ["--trace"], "11:15")
    worker = branch.split("assert lookup")[0] + """function test() -> Int:
    effects [suspend]
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => lookup(0, false))
        val second = group.spawn(() => lookup(0, true))
        (group.join(first), group.join(second))
    return a + b

ignore test()
"""
    check_bounds(worker, ["6:15", "10:5", "16:8"], "(index 1, length 1)", ["--trace"], "", "2:17")
    # Equal results from distinct definitions do not have a common origin.
    mixed = branch.replace("val pos", "var pos").replace("row = [1, 2]", "pos = c + 1")
    for other in ("c + 1", "1", "c"):
        check_bounds(mixed.replace("        pos = c + 1", "        pos = " + other),
                     ["6:15"], "(index 1, length 1)", origin="")
    loop = """function lookup(c: Int, count: Int) -> Int:
    val pos = c + 1
    var i = 0
    var row = [1]
    while i < count:
        row[0] = i
        i = i + 1
    return row[pos]

assert lookup(0, 3) == 2
"""
    check_bounds(loop, ["8:15", "10:8"], "(index 1, length 1)", ["--trace"], "", "2:17")
    changed = loop.replace("val pos", "var pos").replace("row[0] = i", "pos = pos + 1")
    check_bounds(changed, ["8:15"], "(index 4, length 1)", origin="")

    # Both jobs fail. Keep the first observed job's value, source and trace.
    for flags in ([], ["--trace"], ["--data-cost"]):
        check_bounds(bounds_tasks, ["3:5", "12:5", "18:8"],
                     "(index 8, length 2, insertion allows 0 through 2)", flags)
    # Insertion at length is legal. The second job now determines the error.
    second = bounds_tasks.replace("change(8)", "change(2)")
    check_bounds(second, ["8:12", "12:5", "18:8"], "(index 9, length 1)", ["--trace"])
    check_bounds(second.replace("return b.remove_at(pos)", 'ignore "я🌱"[pos]\n    return 0'),
                 ["8:20", "13:5", "19:8"], "(index 9, length 2 Unicode scalars)", ["--trace"])
    check_bounds("var a = [1]\na.insert(-1, 2)\n", ["2:1"], "(index -1, length 1, insertion allows 0 through 1)")
    check_bounds("var a: List[Int] = []\nignore a.remove_at(18446744073709551616)\n",
                 ["2:8"], "(index 18446744073709551616, length 0)")
    source.write_text("var a = [1, 2]\na.insert(2, 5)\nignore a\n")
    budget = ["--list-work-bytes", "112"]
    subprocess.run([cli, "build", *budget, source, app], check=True, timeout=30)
    for command in ([cli, "start-jit", *budget, source], [app]):
        assert "index " not in verify(command, ["2:1"], "E_LIMIT")
    # Propagating the first Err must suppress a later worker's index failure.
    source.write_text("""function probe(i: Int) -> Result[Int, Int]:
    if i == 0:
        return Err(42)
    return Ok([1][i])

function compute() -> Result[Int, Int]:
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => probe(0))
        val second = group.spawn(() => probe(15))
        (group.join(first)?, group.join(second)?)
    return Ok(a + b)

assert compute() == Err(42)
""")
    subprocess.run([cli, "build", "--trace", source, app], check=True, timeout=30)
    for command in ([cli, "start", source], [cli, "start-jit", source], [app]):
        skipped = subprocess.run(command, capture_output=True, timeout=15, check=True)
        assert not skipped.stdout and not skipped.stderr, skipped
    modes(direct, ["2:15"], trace=False)
    modes(direct, ["2:15", "5:12", "9:12"])
    for mode in ("run", "jit"):
        verify([cli, mode, "--trace", source, "compute", "0"], ["2:15", "5:12"])
    modes(indirect, ["2:15", "5:12", "9:12"])
    modes(cursor, ["3:5", "9:12"], "E_OVERFLOW")
    modes(recursive, ["3:18"] + ["4:12"] * 32, truncated=True)
    # Exhaustion at the call instruction itself must retain older recursive
    # frames with the very same source coordinates.
    modes(recursive, ["4:12"] * 8 + ["8:12"], "E_LIMIT", steps=57)
    modes(task, ["2:15", "5:12", "9:5"])
    for _ in range(4):
        verify([app], ["2:15", "5:12", "9:5"])
    # A session survives link errors, so never reuse the previous executable.
    for extra in ([], ["--wall-ms", "5000"]):
        app.unlink()
        result = subprocess.run([cli, "build", "--trace", *extra, "--session", source, app],
                                input="\n:quit\n", text=True, capture_output=True, timeout=30, check=True)
        if not app.is_file() or "error[" in result.stderr:
            raise AssertionError(result)
        verify([app], ["2:15", "5:12", "9:5"])
    session = direct.split("@entry")[0] + "compute(0 as Int[32])\ndivide(0 as Int[32])\n:quit\n"
    for opts in ([], ["--jit"]):
        p = subprocess.run([cli, "repl", "--trace", *opts], input=session, text=True,
                           timeout=15, capture_output=True)
        calls = re.findall(r"called from: <repl:(\d+)>", p.stderr)
        if p.stderr.count("error[E_DIVIDE_ZERO]") != 2 or calls != ["2", "3", "4"]:
            raise AssertionError((opts, p.stderr, calls))

    if sys.platform in ("darwin", "linux"):
        source.write_text(direct)
        for trace in (False, True):
            flags = ["--trace"] if trace else []
            image = root / f"compute-{trace}.nlang"
            subprocess.run([cli, "build-component", *flags, source, "compute", image], check=True, timeout=25)
            args = [source, "compute", image]
            verify([cli, "run-component", *args, "0"], ["2:15", "5:12"] if trace else ["2:15"])
            assert subprocess.check_output([cli, "run-component", *args, "2"], timeout=15) == b"22\n"
            for policy, status in (("one-shot", "released"), ("pinned", "retained")):
                p = subprocess.run([cli, "component-session", *args, policy, "0"],
                                   input=":status\n\n:quit\n", text=True, capture_output=True, timeout=15)
                if (p.returncode != 1 or p.stdout != status + "\n" or p.stderr.count("example.lsyn:2:15") != 2
                        or p.stderr.count("called from:") != 2 * int(trace)):
                    raise AssertionError((policy, p.stdout, p.stderr))
            bundle = root / f"bundle-{trace}"
            subprocess.run([cli, "build-bundle", *flags, bundle, f"report={source}"], check=True, timeout=25)
            verify([bundle / "run", "report"], ["2:15", "5:12", "9:12"] if trace else ["2:15"])

        # A leaf has no calls that would bring the trace object into the image.
        leaf = root / "leaf.nlang"
        subprocess.run([cli, "build-component", "--trace", source, "divide", leaf], check=True, timeout=25)
        verify([cli, "run-component", source, "divide", leaf, "0"], ["2:15"])
        source.write_text(task)
        bundle = root / "tasks"
        subprocess.run([cli, "build-bundle", "--trace", bundle, f"report={source}"], check=True, timeout=25)
        timed = root / "timed-tasks"
        subprocess.run([cli, "build-bundle", "--trace", "--wall-ms", "5000", timed,
                        f"report={source}"], check=True, timeout=25)
        source.unlink()
        for app in (bundle, timed):
            verify([app / "run", "report"], ["2:15", "5:12", "9:5"])
