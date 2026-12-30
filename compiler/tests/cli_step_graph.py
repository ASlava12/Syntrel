"""Cross-check block charges, call multiplicity, rejected cycles and RV64 budget."""
from graphlib import CycleError
from itertools import product
import operator
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "examples/kernel/riscv64"))
from loader_bound import check, costs, read_graph

cli = sys.argv[1]
with tempfile.TemporaryDirectory() as work:
    path = Path(work) / "cost.lsyn"
    path.write_text("""function inc(x: Int) -> Int:
    return x + 1

function branch(x: Int) -> Int:
    if x == 0:
        return inc(inc(x))
    return x

function indirect(fn: (Int) -> Int effects [], x: Int) -> Int:
    return fn(x)

function wrapper(x: Int) -> Int:
    return indirect(inc, x)

function loop(x: Int) -> Int:
    var i = 0
    while i < x:
        i += 1
    return i

function recurse(x: Int) -> Int:
    if x == 0:
        return 0
    return recurse(x - 1)
""")

    def graph(name):
        return read_graph(subprocess.check_output([cli, "step-graph", path, name], text=True, timeout=10))

    totals, depths = costs(graph("branch"), {})
    bound = totals[0]
    assert depths[0] == 2, depths
    for mode in ("run", "jit"):
        for n in (bound, bound - 1):
            p = subprocess.run([cli, mode, "--steps", str(n), path, "branch", "0"],
                               capture_output=True, timeout=10)
            if n == bound:
                assert not p.returncode and p.stdout.strip() == b"2", p
            else:
                assert p.returncode and b"execution step budget exhausted" in p.stderr, p
    for name in ("loop", "recurse"):
        try:
            costs(graph(name), {})
        except CycleError:
            pass
        else:
            raise AssertionError(f"unbounded {name} accepted")
    p = subprocess.run([cli, "step-graph", path, "wrapper"], capture_output=True, timeout=10)
    assert p.returncode and b"direct synchronous calls" in p.stderr and not p.stdout, p

    path.write_text("""function split(flag: Bool) -> UInt[64]:
    var i: UInt[64] = 0
    while i < 9:
        if flag:
            i += 3
        else:
            i += 2
    return i

function nested() -> UInt[64]:
    var i: UInt[64] = 0
    while i < 3:
        var j: UInt[64] = 0
        while j < 5:
            j += 1
        i += 1
    return i

function skipped() -> Int:
    var i = 5
    while i < 0:
        var j = 0
        while j < i:
            j += 1
        i += 1
    return i

function cube() -> Int:
    var i = 0
    while i < 3:
        var j = 0
        while j < 5:
            var k = 0
            while k < 2:
                k += 1
            j += 1
        i += 1
    return i

function repeated() -> Int:
    var i = 0
    var count = 0
    while i < 3:
        var j = 0
        while j < 5:
            var k = 0
            while k < j:
                count += 1
                k += 1
            j += 1
        var n = 6
        while n > i:
            n -= 2
        i += 1
    return count

function product_overflow() -> UInt[64]:
    var i: UInt[64] = 0
    while i < 4294967296:
        var j: UInt[64] = 0
        while j < 4294967296:
            j += 1
        i += 1
    return i

function mutable_limit() -> Int:
    var i = 0
    while i < 5:
        var j = 0
        var n = i
        while j < n:
            j += 1
            n += 1
        i += 1
    return i

function uneven(flag: Bool) -> Int:
    var i = 0
    while i < 10:
        var j = 0
        while j < i:
            j += 2
        if flag:
            i += 2
        else:
            i += 3
    return i

function stale() -> Int:
    var i = 0
    var prev = 100
    while i < 5:
        var j = 0
        while j < prev:
            j += 1
        prev = i
        i += 1
    return i

function wrap() -> Wrapping[UInt[8]]:
    var i: Wrapping[UInt[8]] = 0
    while i < 255:
        i += 2
    return i

function simple() -> Int:
    var i = 0
    while i < 10:
        i += 1
    return i

function wide() -> UInt[64]:
    var i: UInt[64] = 0
    while i < 18446744073709551615:
        i += 1
    return i

function stuck(flag: Bool) -> Int:
    var i = 0
    while i < 8:
        if flag:
            continue
        i += 1
    return i

function reset(flag: Bool) -> Int:
    var i = 0
    while i < 8:
        if flag:
            i = 0
        else:
            i += 1
    return i

function zero() -> Int:
    var i = 0
    while i < 8:
        i += 0
    return i

function negative() -> Int:
    var i = 0
    while i < 8:
        i += -1
    return i

function huge() -> Int:
    var i = 0
    while i < 18446744073709551618:
        i += 2
    return i

function crossing() -> UInt[8]:
    var i: UInt[8] = 254
    while i <= 255:
        i += 2
    return i

function sequential() -> Int:
    var i = -4
    while i <= 3:
        i += 2
    var j = 0
    while 4 > j:
        j += 3
    return i + j
""")
    for name, expected in [
        ("nested", [4, 18]), ("cube", [4, 18, 45]), ("skipped", [0, 1]), ("uneven", [6, 30]),
        ("repeated", [4, 12, 18, 45]), ("simple", [11]), ("split", [6]), ("crossing", [2]), ("sequential", [3, 5]),
    ]:
        functions = graph(name)
        assert sorted(functions[0][2].values()) == expected, functions
        bound = costs(functions, {})[0][0]
        if name == "crossing":  # Checked overflow terminates before the last guard.
            continue
        for args in (["true"], ["false"]) if name in ("split", "uneven") else ([],):
            for mode in ("run", "jit"):
                subprocess.run([cli, mode, "--steps", str(bound), path, name, *args],
                               check=True, stdout=subprocess.PIPE, timeout=10)
    rejected = {name: [] for name in ("wrap", "wide", "stuck", "reset", "zero", "negative", "huge")}
    rejected.update(product_overflow=[4294967297], mutable_limit=[6], stale=[6])
    for name, known in rejected.items():
        functions = graph(name)
        assert list(functions[0][2].values()) == known, functions
        try:
            costs(functions, {})
        except CycleError:
            pass
        else:
            raise AssertionError(f"unbounded {name} accepted")

    # Divide before multiplying triangular counts. The next n overflows.
    for n in (6074000999, 6074001000):
        path.write_text(f"""function large() -> UInt[64]:
    var i: UInt[64] = 0
    while i < {n}:
        var j: UInt[64] = 0
        while j < i:
            j += 1
        i += 1
    return i
""")
        total = n * (n + 1) // 2
        expected = [n + 1] + ([total] if total < 2**64 else [])
        assert list(graph("large")[0][2].values()) == expected

    def verify_batch(definitions, calls, expected):
        path.write_text("\n".join(definitions + ["function all_cases():"] + calls) + "\n")
        functions = graph("all_cases")
        actual = {name: list(bounds.values()) for name, _, bounds in functions.values()
                  if name != "all_cases"}
        assert actual == expected, (actual, expected)
        bound = costs(functions, {})[0][0]
        for mode in ("run", "jit"):
            subprocess.run([cli, mode, "--steps", str(bound), path, "all_cases"],
                           check=True, stdout=subprocess.PIPE, timeout=15)

    # Count both headers independently for each orientation of the triangle.
    for sign in (-1, 1):
        definitions, calls, expected = [], [], {}
        op, flip, update = ("<", ">", "+") if sign == 1 else (">", "<", "-")
        for step, distance, reverse, outer_eq, inner_eq in product(
                (1, 3), (0, 1, 5, 6, 9), (False, True), ("", "="), ("", "=")):
            name = f"nested{len(expected)}"
            guard = f"i {flip}{inner_eq} j" if reverse else f"j {op}{inner_eq} i"
            outer = list(range(0, distance + bool(outer_eq), step))
            body = sum(len(range(0, i + bool(inner_eq), step)) for i in outer)
            expected[name] = [len(outer) + 1, len(outer) + body]
            definitions.append(f"""function {name}() -> Int:
    var count = 0
    var i = 0
    while i {op}{outer_eq} {sign * distance}:
        var j = 0
        while {guard}:
            count += 1
            j {update}= {step}
        i {update}= {step}
    return count
""")
            calls.append(f"    assert {name}() == {body}")
        verify_batch(definitions, calls, expected)

    # Independent reference by enumeration. Exercise both operand orders,
    # inclusive and strict guards, empty ranges and strides that overshoot.
    relations = [("<", operator.lt), ("<=", operator.le), (">", operator.gt), (">=", operator.ge)]
    for ty in ("Int", "Int[8]", "UInt[8]"):
        values = (15, 17, 18, 23, 29) if ty == "UInt[8]" else (-5, -1, 0, 1, 7)
        for (op, predicate), reverse in product(relations, (False, True)):
            definitions, calls, expected = [], [], {}
            up = (op[0] == "<") != reverse
            for start, stop, step in product(values, values, (1, 3, 7)):
                name = f"sample{len(expected)}"
                guard = f"{stop} {op} i" if reverse else f"i {op} {stop}"
                x, visits = start, 1
                while predicate(stop, x) if reverse else predicate(x, stop):
                    x += step if up else -step
                    visits += 1
                expected[name] = visits
                definitions.append(f"""function {name}() -> {ty}:
    var i: {ty} = {start}
    while {guard}:
        i {"+" if up else "-"}= {step}
    return i
""")
                calls.append(f"    assert {name}() == {x}")
            verify_batch(definitions, calls, {k: [v] for k, v in expected.items()})

check(cli)
