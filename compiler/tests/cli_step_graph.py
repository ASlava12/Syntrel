"""Cross-check block charges, call multiplicity, rejected cycles and RV64 budget."""
from graphlib import CycleError
from itertools import product
import operator
import random
import re
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "examples/kernel/riscv64"))
import build_elf
from loader_bound import check, costs, read_graph

cli = sys.argv[1]

def check_graph():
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

function factory() -> (Int) -> Int effects []:
    return inc

function returned(x: Int) -> Int:
    return indirect(factory(), x)

function opaque(x: Int) -> (Int) -> Int effects []:
    if x == 0:
        return inc
    val f: (Int) -> Int effects [] = inc
    val items = [f, f]
    return items[0]

function unknown(x: Int) -> Int:
    return indirect(opaque(x), x)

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

    unsupported("loop", b"unknown loop visit bound", b"while i < x")
    unsupported("recurse", b"recursive call to recurse")
    unsupported("indirect", b"unknown indirect call target", b"return fn(x)")
    assert automatic("wrapper", graph("wrapper")) == 7
    unsupported("trial", b"direct synchronous calls",
                source=Path(__file__).parent / "fixtures/task_scalar_join.lsyn")
    original = path.read_text()
    # Every direct call contributes to the entry-specific ceiling.
    # An unknown argument affects only its own parameter. Forwarded or
    # computed values cannot be treated as literals at the next call.
    path.write_text("""function down(ignored: UInt[32], n: UInt[32]) -> UInt[32]:
    var remaining = n
    var ticks = ignored
    while remaining > 0:
        remaining -= 1
        ticks += 1
    return ticks

function other() -> UInt[32]:
    return down(0, 29)

function both(seed: UInt[32]) -> UInt[32]:
    return down(seed, 3) + other() + down(0, 7)

function zero() -> UInt[32]:
    return down(0, 0)

function mix(n: UInt[32]) -> UInt[32]:
    return down(0, 5) + down(0, n) + down(0, 2)

function up(n: UInt[64]) -> UInt[64]:
    var i: UInt[64] = 0
    while i < n:
        i += 1
    return i

function known() -> UInt[64]:
    return up(11) + up(4)

function dynamic(n: UInt[64]) -> UInt[64]:
    return up(n) + up(1)

function changed(n: UInt[64]) -> UInt[64]:
    return up(8) + up(n + 1)

function ref_literal() -> UInt[64]:
    val f: (UInt[64]) -> UInt[64] effects [] = up
    return up(1) + f(17)

function ref_dynamic(n: UInt[64]) -> UInt[64]:
    val f: (UInt[64]) -> UInt[64] effects [] = up
    return up(1) + f(n)
""")
    for name, visits, args, expected_value in [
        ("both", 30, ["1"], 40), ("zero", 1, [], 0),
        ("mix", 2**32, ["17"], 24), ("known", 12, [], 15),
        ("down", 2**32, ["0", "7"], 7), ("ref_literal", 18, [], 18),
    ]:
        functions = graph(name)
        counts = [n for _, _, total, _, _ in functions.values() for n in total.values()]
        assert counts == [visits], (name, counts)
        budget = automatic(name, functions)
        for mode in ("run", "jit"):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path, name, *args],
                                          timeout=10)
            assert int(out) == expected_value, out
    for name in ("up", "dynamic", "changed", "ref_dynamic"):
        unsupported(name, b"unknown loop visit bound")

    # The limit and the short-circuit boolean must travel on the same
    # edge. Include the strict and reversed forms and a scaled endpoint.
    guarded = """function guarded(n: UInt[64], flag: Bool) -> UInt[64]:
    if flag or n > 7:
        return 0
    var i: UInt[64] = 0
    while i < n:
        i += 1
    return i
"""
    for guard, condition, visits, cap, scale, extra in [
        ("flag or n > 7", "i < n", 8, 7, 1, 0),
        ("flag or n >= 7", "n > i", 7, 6, 1, 0),
        ("7 < n or flag", "i <= n", 9, 7, 1, 1),
        ("flag or n == 0 or n > 7", "n * 2 > i", 15, 7, 2, 0),
        ("n >= 8", "i < 3 * n", 22, 7, 3, 0),
    ]:
        path.write_text(guarded.replace("flag or n > 7", guard).replace("i < n", condition))
        functions = graph("guarded")
        assert list(functions[0][2].values()) == [visits], (guard, functions)
        budget = automatic("guarded", functions)
        for mode, n in product(("run", "jit"), (0, cap, cap+1, 2**64-1)):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path,
                                           "guarded", str(n), "false"], timeout=10)
            assert int(out) == (scale*n + extra if n <= cap else 0), (guard, n, out)

    for bad in [
        guarded.replace("flag or n", "flag and n"),
        guarded.replace("flag or n > 7", "n > 7 and flag"),
        guarded.replace("flag or n > 7", "n < 7 or flag"),
        guarded.replace("n > 7", "n > 9223372036854775808").replace("i < n", "i < n * 2"),
        guarded.replace("var i:", "var limit = n\n    var i:").replace("i < n:", "i < limit:")
               .replace("i += 1", "limit += 1\n        i += 1"),
        guarded.replace("i += 1", "if flag:\n            i += 1"),
    ]:
        path.write_text(bad)
        unsupported("guarded", b"unknown loop visit bound")

    # Exhaust both parenthesizations, both operators, all operand
    # positions and four spellings of the guard. If n > 7 can pass
    # through to the loop, there is no finite 64-bit visit count.
    ops = {"and": operator.and_, "or": operator.or_}
    for pos, x, y, left, guard in product(range(3), ops, ops, (False, True),
                                        ("n > 7", "7 < n", "n >= 8", "8 <= n")):
        terms = ["a", "b"]
        terms.insert(pos, guard)
        p, q, r = terms
        expr = f"({p} {x} {q}) {y} {r}" if left else f"{p} {x} ({q} {y} {r})"
        path.write_text(guarded.replace("flag: Bool", "a: Bool, b: Bool")
                        .replace("flag or n > 7", expr))
        required = True
        for a, b in product((False, True), repeat=2):
            values = [a, b]
            values.insert(pos, True)
            u, v, w = values
            required &= ops[y](ops[x](u, v), w) if left else ops[x](u, ops[y](v, w))
        visits = list(graph("guarded")[0][2].values())
        assert visits == ([8] if required else []), (expr, visits)

    # Three choices (0, 2, 4) and one exhausted bucket at each level.
    # Visiting every node takes 4*(1+3+9) iterations. The bound also
    # includes the possible final failed header check.
    search = """function search(push: Bool) -> Int:
    var choices = array.fill(0 as UInt[64], 3)
    var d: UInt[64] = 0
    var ticks = 0
    while d < 3:
        ticks += 1
        if choices[d] < 5:
            if push and d < 2:
                d += 1
            else:
                choices[d] += 2
        else:
            if d == 0:
                return ticks
            choices[d] = 0
            d -= 1
            choices[d] += 2
    return ticks
"""
    for levels, stop, k in [(3, 5, 3), (3, 4, 2), (3, 1, 1), (5, 10, 5)]:
        path.write_text(search.replace("choices[d] < 5", f"choices[d] < {stop}")
                        .replace("64], 3)", f"64], {levels})")
                        .replace("while d < 3", f"while d < {levels}")
                        .replace("and d < 2", f"and d < {levels-1}"))
        functions = graph("search")
        full = (k + 1) * sum(k**i for i in range(levels))
        assert list(functions[0][2].values()) == [full + 1], functions
        budget = automatic("search", functions)
        for mode, flag in product(("run", "jit"), ("false", "true")):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "search", flag],
                                          timeout=10)
            assert int(out) == (full if flag == "true" else k+1), out

    # Keep the nested rollback case covered even though the loader now
    # returns one level at a time. Skipping depth 1 pops two frames.
    path.write_text(search.replace("""            if d == 0:
                return ticks
            choices[d] = 0
            d -= 1""", """            choices[d] = 0
            while true:
                if d == 0:
                    return ticks
                d -= 1
                if d != 1:
                    break"""))
    nested = graph("search")
    _, _, total, local, parents = nested[0]
    child, = local
    assert local[child] == 3 and total == {child: 53, parents[child]: 53}, nested
    budget = automatic("search", nested)
    for mode in ("run", "jit"):
        out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "search", "true"],
                                      timeout=10)
        assert int(out) == 19, out

    # A shorter retry stride must govern the entire prefix count.
    path.write_text(search.replace("choices[d] += 2", "choices[d] += 1", 1))
    mixed = graph("search")
    assert list(mixed[0][2].values()) == [1 + 6 * (1 + 5 + 25)], mixed
    automatic("search", mixed)

    for bad in [
        search.replace("as UInt[64]", "as Wrapping[UInt[64]]"),
        search.replace("as UInt[64]", "as Saturating[UInt[64]]"),
        search.replace("d: UInt[64]", "d: Wrapping[UInt[64]]"),
        search.replace("d: UInt[64]", "d: Saturating[UInt[64]]"),
        search.replace("choices[d] += 2", "choices[d] = 0"),
        search.replace("choices[d] += 2", "choices[0] += 2"),
        search.replace("choices[d] += 2", "choices[d] += 0"),
        search.replace("choices[d] < 5", "choices[0] < 5"),
        search.replace("choices[d] < 5", "choices[d] < 5 or push"),
        search.replace("d -= 1", "d -= 1\n            choices[d] = 0"),
        search.replace("d -= 1", "d -= 1\n            d += 1"),
        search.replace("d += 1", "d += 2"),
        search.replace("d: UInt[64] = 0", "d: UInt[64] = 1"),
        search.replace("d -= 1\n            choices[d] += 2",
                       "d -= 1\n            choices[d] += 2\n            d -= 1"),
        search.replace("3)", "64)").replace("d < 3", "d < 64"),
    ]:
        path.write_text(bad)
        unsupported("search", b"unknown loop visit bound")

    path.write_text(original)
    totals, depths = costs(graph("branch"), {})
    bound = automatic("branch", graph("branch"))
    assert bound == 9 and depths[0] == 2, depths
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
    automatic("returned", graph("returned"))
    unsupported("unknown", b"unknown indirect call target")
    p = subprocess.run([cli, "step-graph", path, "unknown"], capture_output=True, timeout=10)
    assert p.returncode and b"unknown indirect call target" in p.stderr and not p.stdout, p

    # The two possible factories return different functions. Check both
    # the initial selection and the second call through the returned value.
    factories = (build_elf.SRC / "callbacks.lsyn").read_text()
    path.write_text(factories)
    functions = graph("boot")
    budget = automatic("boot", functions)
    choices = [site for _, blocks, _, _, _ in functions.values()
               for _, _, _, sites in blocks.values() for site in sites if len(site) > 1]
    assert len(choices) == 2 and costs(functions, {})[1][0] == 3
    for mode in ("run", "jit"):
        for arg in (0x53000, 0x51001):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "boot", str(arg)], timeout=10)
            assert int(out) == 83
        p = subprocess.run([cli, mode, "--steps", str(budget-1), path, "boot", str(0x53000)],
                           capture_output=True, timeout=10)
        assert p.returncode and b"execution step budget exhausted" in p.stderr, p
    path.write_text(factories.replace("    return inc", """    val f: (UInt[64]) -> UInt[64] effects [] = inc
    val (g, n) = (f, 0)
    return g"""))
    automatic("boot", graph("boot"))

    # Two factories return nested callable fields. Their neighbour has
    # the same signature but must never contribute to the selected set.
    handlers = (build_elf.SRC / "handlers.lsyn").read_text()

    def targets(source):
        path.write_text(source)
        functions = graph("boot")
        automatic("boot", functions)
        return {functions[i][0] for name, blocks, _, _, _ in functions.values() if name == "apply"
                for _, _, _, sites in blocks.values() for site in sites for i in site}

    assert targets(handlers) == {"inc", "dec"}
    assert targets(handlers.replace("q.first", "q.other")) == {"identity"}
    replaced = handlers.replace("    val (q, n) = (p, x)", """    var q = p
    q.first = q.other
    val n = x""")
    assert targets(replaced) == {"identity"}
    assert targets(replaced.replace("q.first = q.other", "q.first = inc").replace(
        "apply(q.first", "apply(q.other")) == {"identity"}
    joined = handlers[:handlers.index("function boot")] + """function boot(x: UInt[64]) -> UInt[64]:
    var p = incrementer()
    if (x & 1) == 0:
        p = decrementer()
    return select(p, x >> 12) + 1
"""
    assert targets(joined) == {"inc", "dec"}
    mixed = handlers.replace("    return Pair(inc, identity)", """    val p = Pair(inc, identity)
    val items = [p.first, p.first]
    return Pair(items[0], identity)""")
    assert targets(mixed.replace("q.first", "q.other")) == {"identity"}
    path.write_text(mixed)
    unsupported("boot", b"unknown indirect call target in apply")

    # Tag and payload field are independent parts of a callback path.
    dispatch = (build_elf.SRC / "dispatch.lsyn").read_text()
    result = dispatch[:dispatch.index("enum Dispatch")] + """function choose(x: UInt[64]) -> Result[(UInt[64]) -> UInt[64] effects [], (UInt[64]) -> UInt[64] effects []]:
    if x == 0:
        return Ok(dec)
    return Err(inc)

function boot(x: UInt[64]) -> UInt[64]:
    match choose(x & 1):
        case Ok(f):
            return f(x >> 12) + 1
        case Err(g):
            return g(x >> 12) + 1
"""

    def check_variants(source, args):
        path.write_text(source)
        functions = graph("boot")
        budget = automatic("boot", functions)
        sites = sorted((offset, tuple(functions[i][0] for i in site))
                       for _, offset, _, calls in functions[0][1].values() for site in calls)
        assert [names for _, names in sites] == [("choose",), ("dec",), ("inc",)], sites
        for mode in ("run", "jit"):
            for arg in args:
                out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "boot", str(arg)], timeout=10)
                assert int(out) == 83

    check_variants(dispatch, (0x53000, 0x51001, 0x53002, 0x53003))
    check_variants(result, (0x53000, 0x51001))
    indirect_dispatch = dispatch.replace("    match choose(x & 3):", """    val factory: (UInt[64]) -> Option[Dispatch] effects [] = choose
    match factory(x & 3):""")
    check_variants(indirect_dispatch, (0x53000, 0x51001))
    # An opaque fallback leaves the primary field known. An opaque
    # alternative for the same tag and field must poison its entire set.
    opaque = dispatch.replace("        return Some(Dispatch.Ready(dec, inc))", """        val g: (UInt[64]) -> UInt[64] effects [] = inc
        val items = [g, g]
        return Some(Dispatch.Ready(dec, items[0]))""")
    check_variants(opaque, (0x53000, 0x51001))
    path.write_text(opaque.replace("        return Some(Dispatch.Ready(dec, items[0]))", """        if x == 0:
            return Some(Dispatch.Ready(dec, inc))
        return Some(Dispatch.Ready(items[0], inc))""").replace("if x == 0:", "if x < 2:", 1))
    unsupported("boot", b"unknown indirect call target in boot")

    # Inline tables pass through returns, constant and dynamic reads,
    # and Some(value). Only a definite write kills the old target.
    table = (build_elf.SRC / "table.lsyn").read_text()

    def table_targets(source, entry="boot"):
        path.write_text(source)
        functions = graph(entry)
        budget = automatic(entry, functions)
        names = {functions[i][0] for _, _, _, sites in functions[0][1].values()
                 for site in sites for i in site}
        return names - {"handlers"}, budget

    for entry in ("boot", "poll"):
        names, budget = table_targets(table, entry)
        assert names == {"inc", "dec"}
        for mode in ("run", "jit"):
            for arg in (0x53000, 0x51001, 0x53002):
                proc = subprocess.run([cli, mode, "--steps", str(budget), path, entry, str(arg)],
                                      capture_output=True, timeout=10)
                if arg == 0x53002 and entry == "boot":
                    assert proc.returncode and b"E_INDEX" in proc.stderr, proc
                else:
                    assert not proc.returncode and int(proc.stdout) == 83, proc
            proc = subprocess.run([cli, mode, "--steps", str(budget-1), path, entry, str(0x53000)],
                                  capture_output=True, timeout=10)
            assert proc.returncode and b"execution step budget exhausted" in proc.stderr, proc
        for slot, expected in [(0, "dec"), (1, "inc")]:
            fixed = table.replace("table[x & 3]", f"table[{slot}]").replace("get(x & 3)", f"get({slot})")
            assert table_targets(fixed, entry)[0] == {expected}
    dynamic = table.replace("handlers()", "handlers(k: UInt[64])", 1).replace(
        "handlers()", "handlers(x & 1)").replace("table[1]", "table[k]").replace("table[x & 3]", "table[0]")
    assert table_targets(dynamic)[0] == {"inc", "dec"}
    large = table.replace(", 2]", ", 100000]").replace("first, 2", "first, 100000").replace(
        "table[1]", "table[99999]").replace("table[x & 3]", "table[99998]")
    assert table_targets(large)[0] == {"inc", "dec"}
    assert table_targets(large.replace("99998", "0"))[0] == {"dec"}

    nested = table.replace("    val f = table[x & 3]", """    var rows = array.fill(table, 4)
    rows[1][0] = inc
    val f = rows[x & 3][0]""")
    assert table_targets(nested)[0] == {"inc", "dec"}
    assert table_targets(nested.replace("rows[x & 3][0]", "rows[x & 3][1]"))[0] == {"inc"}
    mixed_table = table.replace("    table[1] = inc", """    val items = [first, first]
    table[1] = items[0]""")
    assert table_targets(mixed_table.replace("table[x & 3]", "table[0]"))[0] == {"dec"}
    path.write_text(mixed_table)
    for entry in ("boot", "poll"):
        unsupported(entry, b"unknown indirect call target")
    restored = mixed_table.replace("    return table", "    table[1] = inc\n    return table")
    assert table_targets(restored)[0] == {"inc", "dec"}

    # Explicit operands are ordered. Only the last bucket merges the tail.
    explicit = table[:table.index("    val first:")] + "    return Array(dec, inc)\n\n" + table[table.index("function boot"):]
    for entry in ("boot", "poll"):
        assert table_targets(explicit, entry)[0] == {"inc", "dec"}
        for slot, expected in [(0, "dec"), (1, "inc")]:
            fixed = explicit.replace("table[x & 3]", f"table[{slot}]").replace("get(x & 3)", f"get({slot})")
            assert table_targets(fixed, entry)[0] == {expected}
    tail = explicit.replace(", 2]", ", 34]").replace("Array(dec, inc)", "Array(" + "dec, " * 33 + "inc)")
    for slot in (30, 31, 32, 33):
        names, budget = table_targets(tail.replace("table[x & 3]", f"table[{slot}]"))
        assert names == ({"dec"} if slot == 30 else {"inc", "dec"})
        for mode in ("run", "jit"):
            arg = 0x51000 if slot == 33 else 0x53000
            assert int(subprocess.check_output([cli, mode, "--steps", str(budget), path,
                                                "boot", str(arg)], timeout=10)) == 83
    opaque = tail.replace("    return Array(", """    val other: (UInt[64]) -> UInt[64] effects [] = inc
    val items = [other, other]
    return Array(""").replace(", inc)", ", items[0])")
    assert table_targets(opaque.replace("table[x & 3]", "table[30]"))[0] == {"dec"}
    path.write_text(opaque.replace("table[x & 3]", "table[31]"))
    unsupported("boot", b"unknown indirect call target in boot")
    rows = explicit.replace("    val f = table[x & 3]", """    val rows = Array(table, Array(inc, inc))
    val f = rows[x & 1][0]""")
    assert table_targets(rows)[0] == {"inc", "dec"}
    assert table_targets(rows.replace("][0]", "][1]"))[0] == {"inc"}

    # Upper bounds alone cannot rule out slot 2 under a sparse mask.
    masked = (build_elf.SRC / "masked_table.lsyn").read_text()
    limited, small = table_targets(masked)
    complete, wide = table_targets(masked, "full")
    assert limited == {"dec", "inc"} and complete == limited | {"audit"} and small < wide
    for entry, arg, budget in [("boot", 0x53002, small), ("full", 0x52002, wide)]:
        for mode in ("run", "jit"):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path, entry, str(arg)], timeout=10)
            assert int(out) == 83
            proc = subprocess.run([cli, mode, "--steps", str(budget-1), path, entry, str(arg)],
                                  capture_output=True, timeout=10)
            assert proc.returncode and b"execution step budget exhausted" in proc.stderr, proc
    # Give every slot a distinct target, then compare the compiler's
    # prediction to independent exhaustive evaluation of all three bits.
    slots = "".join(f"function h{i}(x: UInt[64]) -> UInt[64]:\n    return {i}\n\n" for i in range(8))
    slots += """function boot(x: UInt[64]) -> UInt[64]:
    val first: (UInt[64]) -> UInt[64] effects [] = h0
    var items = array.fill(first, 8)
"""
    slots += "".join(f"    items[{i}] = h{i}\n" for i in range(1, 8))
    for mask in range(8):
        for force in range(8):
            path.write_text(slots + f"    val fn = items[(x & {mask}) | {force}]\n    return fn(x)\n")
            functions = graph("boot")
            actual = {functions[i][0] for _, _, _, sites in functions[0][1].values()
                      for site in sites for i in site}
            expected = {f"h{(x & mask) | force}" for x in range(8)}
            assert actual == expected, (mask, force, actual, expected)
    assert table_targets(table.replace("get(x & 3)", "get(x & 2)"), "poll")[0] == {"dec"}
    assert table_targets(mixed_table.replace("x & 3]", "x & 2]"))[0] == {"dec"}
    # A merged tail bucket still includes index 32 even though 31 is impossible.
    assert table_targets(large.replace("table[99998]", "table[x & 32]"))[0] == {"dec", "inc"}
    assert table_targets(large.replace("table[99998]", "table[x & 15]"))[0] == {"dec"}
    write = masked.replace("    val f = table[x & 5]", """    var items = table
    items[x & 5] = dec
    val f = items[2]""")
    assert table_targets(write)[0] == {"audit"}
    assert table_targets(write.replace("items[2]", "items[1]"))[0] == {"dec", "inc"}
    assert table_targets(write.replace("x & 5", "x & 0").replace("items[2]", "items[0]").replace(
        "items[x & 0] = dec", "items[x & 0] = inc"))[0] == {"inc"}
    guarded = masked.replace("    val f = table[x & 5]", """    if x >= 2:
        return 0
    val f = table[x]""")
    assert table_targets(guarded)[0] == limited
    joined = masked.replace("    val f = table[x & 5]", """    var i: UInt[64] = 0
    if x > 0:
        i = 4
    val f = table[i]""")
    assert table_targets(joined)[0] == {"dec"}
    assert table_targets(joined.replace("i = 4", "i = 2"))[0] == {"dec", "audit"}
    loop_table = masked.replace("    val f = table[x & 5]\n    return f(x >> 12) + 1", """    var i: UInt[64] = 1
    var n = x
    while i < 6:
        val f = table[i]
        n = f(n)
        i += 2
    return n""")
    assert table_targets(loop_table)[0] == limited
    assert table_targets(loop_table.replace("i += 2", "i += 1"))[0] == complete

    # Shared zero and one bits survive joins. A later edge may change
    # only the masks, with no change at all to the numeric upper bound.
    assert table_targets(masked, "joined")[0] == limited
    assert table_targets(masked, "cycle")[0] == limited
    odd = masked.replace("var slot = x & 5", "var slot = (x & 4) | 1").replace(
        "        slot = (x & 4) | 1", "        slot = 1")
    assert table_targets(odd, "joined")[0] == {"inc"}
    assert table_targets(odd.replace("        slot = 1", "        slot = 0"), "joined")[0] == limited
    late = masked.replace("var slot = x & 1", "var slot = x & 5").replace("slot ^= 4", "slot = x & 2")
    assert table_targets(late, "cycle")[0] == complete
    # Shift a bit down on successive backedges. The solver must drop
    # provisional masks as well as ranges at its widening threshold.
    deep = masked.replace("var slot = x & 1", "var slot = x & 256").replace(
        "slot ^= 4", "slot = slot >> 1").replace("while i < 2", "while i < 8").replace(
        "val f = table[slot]", "val f = table[slot & 7]")
    assert table_targets(deep, "cycle")[0] == complete
    for expr, expected in [("((x & 1) << 2) | 1", {"inc"}), ("(~x) & 5", limited),
                           ("(x >> 64) | 1", {"inc"}), ("(x & 5) ^ 2", {"audit", "dec"})]:
        variant = masked.replace("var slot = x & 5", f"var slot = {expr}").replace(
            "        slot = (x & 4) | 1", f"        slot = {expr}")
        assert table_targets(variant, "joined")[0] == expected, expr
    for source, entry, args in [(masked, "joined", (0x53002, 0x51008, 0x5100c)),
                                (masked, "cycle", (0x53000, 0x4f001)),
                                (late, "cycle", (0x52002,)), (deep, "cycle", (0x58100,))]:
        _, budget = table_targets(source, entry)
        for mode in ("run", "jit"):
            for arg in args:
                out = subprocess.check_output([cli, mode, "--steps", str(budget), path, entry, str(arg)], timeout=10)
                assert int(out) == 83, (entry, arg, out)

    # Cross-check joins and backedges against concrete traces. Losing
    # precision is safe, but losing even one reachable target is not.
    rng = random.Random(161)
    for case in range(128):
        m, n, b, c, toggle, mask = [rng.randrange(8) for _ in range(6)]
        shift = rng.randrange(4)
        steps = rng.randrange(1, 11)
        path.write_text(slots + f"""    var slot = (x & {m}) | {b}
    if (x & 8) != 0:
        slot = (x & {n}) | {c}
    var i: UInt[64] = 0
    var value: UInt[64] = 0
    while i < {steps}:
        val fn = items[slot]
        value = fn(x)
        slot = (((slot ^ {toggle}) >> {shift}) | (x & {mask})) & 7
        i += 1
    return value
""")
        functions = graph("boot")
        actual = {functions[i][0] for _, _, _, sites in functions[0][1].values()
                  for site in sites for i in site}
        for x in range(16):
            slot = ((x & n) | c) if x & 8 else ((x & m) | b)
            for _ in range(steps):
                assert f"h{slot}" in actual, (case, x, slot, actual, path.read_text())
                last = slot
                slot = (((slot ^ toggle) >> shift) | (x & mask)) & 7
            if x == case % 16:
                out = subprocess.check_output([cli, "jit", path, "boot", str(x)], timeout=10)
                assert int(out) == last, (case, x, last, out, path.read_text())

    # dispatch receives arguments directly and via route. No site may
    # use a partial summary, even if a later caller is recursive.
    def dispatch_targets(source, entry="through", recursive=False):
        path.write_text(source)
        functions = graph(entry)
        if not recursive:
            automatic(entry, functions)
        return {functions[i][0] for name, blocks, _, _, _ in functions.values() if name == "dispatch"
                for _, _, _, sites in blocks.values() for site in sites for i in site} - {"handlers"}

    assert dispatch_targets(masked) == limited
    assert dispatch_targets(masked, "dispatch") == complete
    assert dispatch_targets(masked, "route") == complete
    assert dispatch_targets(masked.replace("route(x & 5,", "route(x,")) == complete
    assert {"inc", "audit"} <= dispatch_targets(masked.replace("route(x & 5,", "route(2,"))
    assert dispatch_targets(masked.replace("route(x & 5,", "route(x & 4,").replace(
        "dispatch((x & 4) | 1,", "dispatch(0,")) == {"dec"}
    # A caller's guard and a loop stride constrain a forwarded index.
    prefix = masked[:masked.index("function through")]
    guarded = prefix + """function through(x: UInt[64]) -> UInt[64]:
    if x >= 2:
        return 0
    return route(x, x)
"""
    assert dispatch_targets(guarded) == limited
    strided = prefix + """function through(x: UInt[64]) -> UInt[64]:
    var i: UInt[64] = 1
    var value = x
    while i < 6:
        value = route(i, value)
        i += 2
    return value
"""
    assert dispatch_targets(strided) == limited
    assert dispatch_targets(strided.replace("i += 2", "i += 1")) == complete
    recursive = masked.replace("    return dispatch(slot, n)", """    if n > 0:
        return route(slot + 1, n - 1)
    return dispatch(slot, n)""").replace("route(x & 5,", "route(0,")
    assert dispatch_targets(recursive, recursive=True) == complete
    unsupported("through", b"recursive call")
    indirect = masked.replace("    return dispatch((x & 4) | 1, x >> 12)", """    val fn: (UInt[64], UInt[64]) -> UInt[64] effects [] = dispatch
    return fn(2, x >> 12)""")
    assert dispatch_targets(indirect) == complete
    for source, args in [(masked, (0x53002, 0x51001, 0x51008, 0x5100c)),
                         (indirect, (0x53002, 0x52008))]:
        path.write_text(source)
        budget = automatic("through", graph("through"))
        for mode in ("run", "jit"):
            for arg in args:
                out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "through", str(arg)], timeout=10)
                assert int(out) == 83, (arg, out)

    # The index returns through two functions before it becomes an
    # argument to route. All successful exits must contribute.
    assert dispatch_targets(masked, "returned") == limited
    wide = masked.replace("    return (x & 4) | 1", "    return x & 7")
    assert dispatch_targets(wide, "returned") == complete
    assert dispatch_targets(wide.replace("return x & 7", "return x"), "returned") == complete
    assert dispatch_targets(masked.replace("return x & 5", "return 1"), "returned") == {"inc"}
    # The caller supplies the only mask. The result is forwarded unchanged.
    identity = masked.replace("return choose_slot(x)", "return x").replace(
        "route(select_slot(x)", "route(select_slot(x & 5)")
    assert dispatch_targets(identity, "returned") == limited
    # A second call site may widen the common return summary.
    shared = identity.replace("    return route(select_slot(x & 5), x >> 12)", """    if x == 0:
        return route(select_slot(2), x >> 12)
    return route(select_slot(x & 5), x >> 12)""")
    assert dispatch_targets(shared, "returned") == complete
    via_pointer = masked.replace("    return choose_slot(x)", """    val fn: (UInt[64]) -> UInt[64] effects [] = choose_slot
    return fn(x)""")
    assert dispatch_targets(via_pointer, "returned") == limited
    recursive_result = masked.replace("    return choose_slot(x)", """    if x > 0:
        return select_slot(x - 1)
    return x & 5""")
    assert dispatch_targets(recursive_result, "returned", recursive=True) == complete
    unsupported("returned", b"recursive call")
    for source, args in [(masked, (0x53002, 0x51001, 0x51008, 0x5100c)),
                         (wide, (0x5200a, 0x53002))]:
        path.write_text(source)
        budget = automatic("returned", graph("returned"))
        for mode in ("run", "jit"):
            for arg in args:
                out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "returned", str(arg)], timeout=10)
                assert int(out) == 83, (arg, out)

    # Resolve all possible selectors before narrowing the next call.
    # In chained, the first lookup excludes raw_slot only after a pass.
    assert dispatch_targets(masked, "indirect") == limited
    assert dispatch_targets(masked, "chained") == limited
    selectors = graph("chained")
    choices = [{selectors[i][0] for i in site} for _, _, _, sites in selectors[0][1].values()
               for site in sites if len(site) > 1]
    assert choices == [{"even_slot", "odd_slot"}] * 2, choices
    unrestricted = masked.replace("        select = odd_slot", "        select = raw_slot")
    assert dispatch_targets(unrestricted, "indirect") == complete
    # In the chain, raw_slot can now select itself and ultimately audit.
    assert dispatch_targets(unrestricted, "chained") == complete
    unknown = masked.replace("        select = odd_slot", "        select = (v) => x")
    assert dispatch_targets(unknown, "indirect") == complete
    captured = masked.replace("        select = odd_slot", "        select = (v) => (v & 4) | (x & 1)")
    assert dispatch_targets(captured, "indirect") == limited
    opaque = masked.replace("        select = odd_slot", """        val other: (UInt[64]) -> UInt[64] effects [] = raw_slot
        val items = [other]
        select = items[0]""")
    path.write_text(opaque)
    unsupported("indirect", b"unknown indirect call target")
    for source, entry, args in [(masked, "indirect", (0x53000, 0x53004, 0x51008, 0x5100c)),
                                (masked, "chained", (0x53004, 0x51008, 0x5100c)),
                                (unrestricted, "indirect", (0x5200a,)),
                                (unrestricted, "chained", (0x5200a,)),
                                (captured, "indirect", (0x53008, 0x51009))]:
        path.write_text(source)
        budget = automatic(entry, graph(entry))
        for mode in ("run", "jit"):
            for arg in args:
                out = subprocess.check_output([cli, mode, "--steps", str(budget), path, entry, str(arg)], timeout=10)
                assert int(out) == 83, (entry, arg, out)

    # Propagate the first visible argument through both alternatives.
    # The unrestricted second argument must never be treated as the slot.
    assert dispatch_targets(masked, "delegated") == limited
    broader = masked.replace("return send(x & 5,", "return send(x & 7,")
    assert dispatch_targets(broader, "delegated") == complete
    # Another caller expands the set even if the indirect site is narrow.
    direct = masked.replace("    return send(x & 5,", """    if x == 2:
        return dispatch(x, x)
    return send(x & 5,""")
    assert dispatch_targets(direct, "delegated") == complete
    # Hidden captures are separate from operands. Only the visible
    # parameter has a proven mask, the captured input remains arbitrary.
    explicit = masked.replace("        send = route", "        send = (slot, n) => dispatch(slot, x >> 12)")
    hidden = masked.replace("        send = route", "        send = (slot, n) => dispatch(x & 7, n)")
    assert dispatch_targets(explicit, "delegated") == limited
    assert dispatch_targets(hidden, "delegated") == complete
    predicate = masked + """
function check_slot(slot: UInt[64]) -> Bool:
    return dispatch(slot, 3) > 0

function check_indirect(x: UInt[64]) -> Bool:
    val check: (UInt[64]) -> Bool effects [] = check_slot
    return check(x & 5)
"""
    assert dispatch_targets(predicate, "check_indirect") == limited
    for source, args in [(masked, (0x53000, 0x51001, 0x53008, 0x5100d)),
                         (broader, (0x52002, 0x5200a)),
                         (explicit, (0x53008, 0x5100d)), (hidden, (0x5200a,))]:
        path.write_text(source)
        budget = automatic("delegated", graph("delegated"))
        for mode in ("run", "jit"):
            for arg in args:
                out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "delegated", str(arg)], timeout=10)
                assert int(out) == 83, (arg, out)

    # Resolve send first, then its handler argument. The two independent
    # selections must both be charged, including through a closure.
    forwarded = (build_elf.SRC / "forwarded.lsyn").read_text()
    captured = forwarded.replace("    return send(handler, x >> 12) + 1", """    val wrap: Handler = (n) => send(handler, n)
    return wrap(x >> 12) + 1""")
    for source in (forwarded, captured):
        path.write_text(source)
        functions = graph("boot")
        budget = automatic("boot", functions)
        choices = [{functions[i][0] for i in site} for _, blocks, _, _, _ in functions.values()
                   for _, _, _, sites in blocks.values() for site in sites if len(site) > 1]
        assert len(choices) == 2 and {"inc", "dec"} in choices and {"apply", "relay"} in choices, choices
        for mode in ("run", "jit"):
            for arg in (0x53000, 0x51001, 0x53008, 0x51009):
                out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "boot", str(arg)], timeout=10)
                assert int(out) == 83, (arg, out)
    # Equal arity and return kind do not make a handler compatible
    # with a sender. Keep the two callable fields separate.
    packed = forwarded[:forwarded.index("function boot")] + """struct Pair:
    first: Handler
    second: Handler

function invoke(pair: Pair) -> UInt[64]:
    return pair.first(82)

function boot(x: UInt[64]) -> UInt[64]:
    val send: (Pair) -> UInt[64] effects [] = invoke
    return send(Pair(inc, dec))
"""
    path.write_text(packed)
    functions = graph("boot")
    automatic("boot", functions)
    assert {functions[i][0] for name, blocks, _, _, _ in functions.values() if name == "invoke"
            for _, _, _, sites in blocks.values() for site in sites for i in site} == {"inc"}
    wrapped = (build_elf.SRC / "wrapped.lsyn").read_text()
    nested = wrapped.replace("val slots = handlers() as Slots",
                             "val rows = array.fill(handlers(), 4)\n    val slots = rows[x & 3] as Slots")
    second = wrapped.replace("struct Request:", "struct Request:\n    fallback: Action").replace(
        "Request.try_create(action,", "Request.try_create(Action(dec), action,")
    for program, entry, targets, args in [
        (wrapped, "boot", {"handlers", "inc", "dec"}, (0x53000, 0x51001)),
        (nested, "boot", {"handlers", "inc", "dec"}, (0x53000, 0x51001)),
        (wrapped.replace("slots[x & 1]", "slots[1]"), "boot", {"handlers", "inc"}, (0x51001,)),
        (wrapped, "checked", {"inc"}, (0x51001, 0x53002)),
        (second, "checked", {"inc"}, (0x51001,)),
    ]:
        path.write_text(program)
        functions = graph(entry)
        budget = automatic(entry, functions)
        assert {functions[i][0] for _, _, _, sites in functions[0][1].values()
                for site in sites for i in site} == targets, functions
        for arg in args:
            for mode in ("run", "jit"):
                assert subprocess.check_output([cli, mode, "--steps", str(budget), path, entry,
                                                str(arg)], timeout=10).strip() == b"83"
    mixed = wrapped.replace("    return Table(Array(Action(dec), Action(inc)))", """    val other: Handler = inc
    val items = [other, other]
    return Table(Array(Action(dec), Action(items[0])))""")
    path.write_text(mixed)
    unsupported("boot", b"unknown indirect call target in boot")
    path.write_text(mixed.replace("slots[x & 1]", "slots[0]"))
    automatic("boot", graph("boot"))

    # A direct call cannot override an unresolved indirect source.
    path.write_text(forwarded[:forwarded.index("function boot")] + """type Sender = (Handler, UInt[64]) -> UInt[64] effects []
distinct type Wrapped = Sender

function boot(x: UInt[64]) -> UInt[64]:
    if x == 0:
        return apply(inc, x)
    val first: Sender = apply
    val items = [first, first]
    val send = Wrapped(items[0]) as Sender
    return send(dec, x)
""")
    unsupported("boot", b"unknown indirect call target in boot", b"unknown indirect call target in apply")

    # The most expensive callback is shallower. Charge the maximum once
    # per invocation, preserving repeated calls and loop-carried choices.
    path.write_text("""function inc(x: Int) -> Int:
    return x + 1

function heavy(x: Int) -> Int:
    return x + 1 + 1 + 1 + 1 + 1

function deep(x: Int) -> Int:
    return inc(x)

function twice(f: (Int) -> Int effects [], x: Int) -> Int:
    return f(x) + f(x)

function choose(b: Bool) -> Int:
    var f: (Int) -> Int effects [] = deep
    if b:
        f = heavy
    return twice(f, 2)

function repeat(b: Bool) -> Int:
    var f: (Int) -> Int effects [] = inc
    var i = 0
    var total = 0
    while i < 4:
        if b:
            f = heavy
        total += f(i)
        i += 1
    return total

function rec(x: Int) -> Int:
    if x == 0:
        return 0
    return rec(x - 1)

function bad(b: Bool) -> Int:
    var f: (Int) -> Int effects [] = inc
    if b:
        f = rec
    return twice(f, 3)

function mixed(b: Bool, g: (Int) -> Int effects []) -> Int:
    var f: (Int) -> Int effects [] = inc
    if b:
        f = g
    return twice(f, 3)
""")
    unsupported("bad", b"recursive call to rec")
    unsupported("mixed", b"unknown indirect call target in twice")
    for name, depth, expected in [("choose", 4, (14, 6)), ("repeat", 2, (26, 10))]:
        functions = graph(name)
        budget = automatic(name, functions)
        assert costs(functions, {})[1][0] == depth
        for mode in ("run", "jit"):
            for flag, value in zip(("true", "false"), expected):
                out = subprocess.check_output([cli, mode, "--steps", str(budget), path, name, flag], timeout=10)
                assert int(out) == value
            if name == "choose":
                p = subprocess.run([cli, mode, "--steps", str(budget - 1), path, name, "true"],
                                   capture_output=True, timeout=10)
                assert p.returncode and b"execution step budget exhausted" in p.stderr, p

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
        bound = automatic(name, functions)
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
        if total < 2**64:
            unsupported("large", b"exceeds the largest finite budget", b"while j < i")


def check_loops():
    def verify_batch(definitions, calls, expected):
        path.write_text("\n".join(definitions + ["function all_cases():"] + calls) + "\n")
        functions = graph("all_cases")
        actual = {name: list(bounds.values()) for name, _, bounds, _, _ in functions.values()
                  if name != "all_cases" and not name.startswith(("range::[", "<method:Range["))}
        assert actual == expected, (actual, expected)
        bound = automatic("all_cases", functions)
        for mode in ("run", "jit"):
            subprocess.run([cli, mode, "--steps", str(bound), path, "all_cases"],
                           check=True, stdout=subprocess.PIPE, timeout=15)

    # Core range iterators use a clamped successor and an exclusive stop.
    definitions, calls, expected = [], [], {}
    cases = list(product((-5, 0, 7), (-6, 0, 8), (-4, -1, 1, 3)))
    big = 2**160
    cases.extend([(big, big+10, 4), (-big, -big-10, -4), (-big, big, big+1),
                  (big, -big, -big), (4, 4, big)])
    for index, (start, stop, stride) in enumerate(cases):
        name = f"walk_{index}"
        count = len(range(start, stop, stride))
        definitions.append(f"""function {name}() -> Int:
    var n = 0
    for i in range({start}, {stop}, {stride}):
        n += 1
    return n
""")
        expected[name] = [count+1]
        calls.append(f"    assert {name}() == {count}")
    verify_batch(definitions, calls, expected)

    path.write_text("""function fixed() -> Int:
    var n = 0
    for i in range(0 as UInt[8], 255 as UInt[8], 127):
        n += 1
    return n

function nested() -> Int:
    var n = 0
    for i in range(3):
        if i == 1:
            continue
        for j in range(6, -2, -3):
            n += 1
    return n

function dynamic(limit: Int) -> Int:
    var n = 0
    for i in range(limit):
        n += 1
    return n

function stride(step: Int) -> Int:
    var n = 0
    for i in range(0, 5, step):
        n += 1
    return n

struct Repeat:
    n: Int

impl Iterator[Int] for Repeat:
    function next(self: Self) -> Option[(Int, Self)]:
        return Some((self.n, self))

function forever() -> Int:
    var n = 0
    for i in Repeat(3):
        n += 1
    return n

function excessive() -> Int:
    var n = 0
    for i in range(18446744073709551615):
        n += 1
    return n
""")
    for name, visits, count in (("fixed", [4], 3), ("nested", [4, 12], 6)):
        functions = graph(name)
        assert sorted(functions[0][2].values()) == visits, functions
        budget = automatic(name, functions)
        for mode in ("run", "jit"):
            assert int(subprocess.check_output([cli, mode, "--steps", str(budget), path, name],
                                               timeout=10)) == count
    unsupported("forever", b"unknown loop visit bound", b"for i in Repeat")
    for name in ("dynamic", "stride", "excessive"):
        unsupported(name, b"unknown loop visit bound", b"for i in range")

    examples = Path(__file__).resolve().parents[2] / "examples/working"
    for filename, name, visits, output in (
        ("million_sum", "main", 1000001, None),
        ("large_list", "main", 70001, b"70000"),
        ("deferred_cleanup", "visited", 6, b"[10, 0, 11, 1, 2, 3]"),
    ):
        path.write_text((examples / (filename + ".lsyn")).read_text())
        functions = graph(name)
        assert list(functions[0][2].values()) == [visits], functions
        budget = automatic(name, functions)
        if output is None:  # Keep the million-iteration run out of the fast suite.
            continue
        entry = name == "main"
        for mode in (("start", "start-jit") if entry else ("run", "jit")):
            args = [cli, mode, "--steps", str(budget), path]
            if not entry:
                args.append(name)
            assert subprocess.check_output(args, timeout=10).strip() == output

    # Sum exclusive inner lengths independently, including empty portions
    # of a progression and opposite directions of the two loops.
    for left in (False, True):
        definitions, calls, expected = [], [], {}
        for (start, stop, delta), fixed, step in product(
                ((-9, 12, 2), (13, -17, -3), (0, 0, 1), (-19, 34, 7),
                 (2, 6, 9), (big, big+30, 7), (-big, -big-27, -4)),
                (-2, 4), (-7, -3, -1, 1, 4, 9)):
            if abs(start) >= big:
                fixed += start
            outer = range(start, stop, delta)
            body = sum(len(range(i, fixed, step) if left else range(fixed, i, step)) for i in outer)
            args = f"i, {fixed}" if left else f"{fixed}, i"
            name = f"dependent{len(expected)}"
            expected[name] = [len(outer)+1, len(outer)+body]
            definitions.append(f"""function {name}() -> Int:
    var count = 0
    for i in range({start}, {stop}, {delta}):
        for j in range({args}, {step}):
            count += 1
    return count
""")
            calls.append(f"    assert {name}() == {body}")
        verify_batch(definitions, calls, expected)

    path.write_text("""function skipped() -> Int:
    var count = 0
    for i in range(10):
        if i == 2:
            continue
        for j in range(i):
            count += 1
    return count

function repeated() -> Int:
    var count = 0
    for k in range(3):
        for i in range(5):
            for j in range(i):
                for t in range(2):
                    count += 1
    return count

function fixed() -> Int:
    var count = 0
    for i in range(250 as UInt[8], 255 as UInt[8], 2):
        for j in range(i, 249 as UInt[8], -2):
            count += 1
    return count

function equal() -> Int:
    var count = 0
    for i in range(3):
        for j in range(i, i):
            count += 1
    return count

function changed(flag: Bool) -> Int:
    var count = 0
    for i in range(5):
        var stop = i
        if flag:
            stop = 200
        for j in range(stop):
            count += 1
    return count
""")
    with path.open("a") as source:
        source.write("\n" + (examples / "pair_count.lsyn").read_text())
    for name, visits, count in (
        ("skipped", [11, 55], 43), ("repeated", [4, 18, 45, 90], 60),
        ("fixed", [4, 9], 6), ("equal", [4, 3], 0), ("count_pairs", [11, 55], 45),
    ):
        functions = graph(name)
        assert list(functions[0][2].values()) == visits, functions
        budget = automatic(name, functions)
        for mode in ("run", "jit"):
            assert int(subprocess.check_output([cli, mode, "--steps", str(budget), path, name],
                                               timeout=10)) == count
    unsupported("changed", b"unknown loop visit bound", b"for j in range(stop)")

    # Shifted endpoints can move together or against each other. Cross-check
    # their signed difference and clipping with Python's half-open ranges.
    definitions, calls, expected = [], [], {}
    forms = [("i + 1", lambda i: i+1), ("3 - i", lambda i: 3-i),
             ("-i", lambda i: -i), ("2 + i - 5", lambda i: i-3),
             ("7 - (i - 4)", lambda i: 11-i), ("0", lambda i: 0)]
    for (left, lo), (right, hi), step in product(forms, forms, (-3, 2)):
        name = f"shifted{len(expected)}"
        outer = range(14, -12, -3)
        count = sum(len(range(lo(i), hi(i), step)) for i in outer)
        expected[name] = [len(outer)+1, len(outer)+count]
        definitions.append(f"""function {name}() -> Int:
    var count = 0
    for i in range(14, -12, -3):
        for j in range({left}, {right}, {step}):
            count += 1
    return count
""")
        calls.append(f"    assert {name}() == {count}")
    verify_batch(definitions, calls, expected)

    path.write_text("""function reverse() -> Int:
    var n = 0
    for i in range(10):
        for j in range(i - 1, 10 - i):
            n += 1
    return n

function forward() -> Int:
    var n = 0
    for i in range(10):
        val stop = i + 1
        if i == 3:
            continue
        for j in range(stop):
            n += 1
    return n

function checked() -> Int:
    var n = 0
    for i in range(252 as UInt[8], 255 as UInt[8]):
        for j in range(i, i + 2):
            n += 1
    return n

function wrap() -> Int:
    var n = 0
    for i in range(252 as Wrapping[UInt[8]], 255 as Wrapping[UInt[8]]):
        for j in range(i + 2, i):
            n += 1
    return n

function saturate() -> Int:
    var n = 0
    for i in range(252 as Saturating[UInt[8]], 255 as Saturating[UInt[8]]):
        for j in range(i + 2, i):
            n += 1
    return n

function mixed(flag: Bool) -> Int:
    var n = 0
    for i in range(10):
        var stop = i + 1
        if flag:
            stop = i + 100
        for j in range(stop):
            n += 1
    return n
""")
    with path.open("a") as source:
        source.write("\n" + (examples / "lower_triangle.lsyn").read_text())
    for name, visits, count in (("count_cells", [11, 65], 55), ("reverse", [11, 46], 36),
                                ("forward", [11, 65], 51), ("checked", [4, 9], None)):
        functions = graph(name)
        assert list(functions[0][2].values()) == visits, functions
        budget = automatic(name, functions)
        for mode in ("run", "jit"):
            p = subprocess.run([cli, mode, "--steps", str(budget), path, name],
                               capture_output=True, timeout=10)
            if count is None:
                assert p.returncode and b"E_OVERFLOW" in p.stderr, p
            else:
                assert not p.returncode and int(p.stdout) == count, p
    for name in ("wrap", "saturate", "mixed"):
        unsupported(name, b"unknown loop visit bound", b"for j in range")
    assert int(subprocess.check_output([cli, "run", path, "wrap"], timeout=10)) == 254

    # A huge translation cancels out even when the intermediate spans
    # hundreds of bits. The two endpoints differ by exactly three.
    path.write_text(f"""function translated() -> Int:
    var n = 0
    for i in range(5):
        for j in range({big} - i, {big+3} - i):
            n += 1
    return n
""")
    functions = graph("translated")
    assert list(functions[0][2].values()) == [6, 20], functions
    budget = automatic("translated", functions)
    assert int(subprocess.check_output([cli, "run", "--steps", str(budget), path, "translated"],
                                       timeout=10)) == 15

    # These must be evaluated without enumerating the outer range.
    for n in (6074000999, 6074001000):
        path.write_text(f"""function huge() -> Int:
    var count = 0
    for i in range({n}):
        for j in range(i):
            count += 1
    return count
""")
        total = n*(n+1)//2
        expected = [n+1, total] if total < 2**64 else [n+1]
        assert list(graph("huge")[0][2].values()) == expected
        unsupported("huge", b"exceeds the largest finite budget" if total < 2**64
                    else b"unknown loop visit bound")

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

    path.write_text("""function plain(x: UInt[64]) -> UInt[64]:
    var bits = x
    while bits != 0:
        bits = bits >> 1
    return bits

function flipped(x: UInt[8]) -> UInt[8]:
    var bits = x & 31
    while 0 != bits:
        bits = bits >> 2
    return bits

function right(x: UInt[16]) -> UInt[16]:
    var bits = x >> 5
    while bits > 0:
        bits = bits >> 3
    return bits

function big(x: UInt[128]) -> UInt[128]:
    var bits = x
    while 0 < bits:
        bits = bits >> 7
    return bits

function dynamic(x: UInt[8], n: UInt[64]) -> UInt[64]:
    var i: UInt[64] = 0
    while i < n:
        var bits = x
        while bits != 0:
            bits = bits >> 2
        i += 1
    return i

function cond(x: UInt[8], flag: Bool) -> UInt[8]:
    var bits = x
    while bits != 0:
        if flag:
            bits = bits >> 2
        else:
            bits = bits >> 3
    return bits

function fixed(x: UInt[8]) -> UInt[64]:
    var i: UInt[64] = 0
    while i < 3:
        var bits = x
        while bits != 0:
            bits = bits >> 2
        i += 1
    return i

function signed(x: Int[8]) -> Int[8]:
    var bits = x
    while bits != 0:
        bits = bits >> 1
    return bits

function bypass(x: UInt[8], skip: Bool) -> UInt[8]:
    var bits = x
    while bits != 0:
        if skip:
            continue
        bits = bits >> 1
    return bits

function nonzero(x: UInt[8]) -> UInt[8]:
    var bits = x
    while bits != 1:
        bits = bits >> 1
    return bits

function variable(x: UInt[8], n: UInt[64]) -> UInt[8]:
    var bits = x
    while bits != 0:
        bits = bits >> n
    return bits

function noop(x: UInt[8]) -> UInt[8]:
    var bits = x
    while bits != 0:
        bits = bits >> 0
    return bits

function scatter(flag: Bool) -> UInt[64]:
    var mask: UInt[64] = 0
    var i: UInt[64] = 0
    while i < 80:
        mask = mask | ((1 as UInt[64]) << (i >> 1))
        i += 2
    if flag:
        mask = mask | 9223372036854775808
    while mask != 0:
        mask = mask >> 1
    return mask
""")
    for name, counts in [
        ("plain", [65]), ("flipped", [4]), ("right", [5]), ("big", [20]), ("cond", [5]),
        ("fixed", [4, 15]), ("scatter", [41, 65]), ("signed", []), ("bypass", []),
        ("nonzero", []), ("variable", []), ("noop", []),
    ]:
        functions = graph(name)
        assert list(functions[0][2].values()) == counts and not functions[0][3], functions
    unknown = graph("dynamic")
    assert not unknown[0][2] and list(unknown[0][3].values()) == [5], unknown
    # Even a manual bound for the outer loop cannot turn the inner
    # per-entry count into a total. It still needs an entry multiplier.
    outer = next(i for i, (_, _, edges, _) in unknown[0][1].items() if len(edges) == 2)
    try:
        costs(unknown, {"dynamic": {outer: 101}})
    except CycleError:
        pass
    else:
        raise AssertionError("a local shift bound was treated as a per-call bound")

    # Reuse the guarded offset as a bit index. Clearing bits may preserve
    # the bound, but joining an extra high bit (scatter above) must widen it.
    for words in (2, 6, 32, 80, 126, 128):
        path.write_text(f"""function bitmap(x: UInt[64]) -> UInt[64]:
    var mask: UInt[64] = 0
    var i: UInt[64] = 0
    while i < {words}:
        mask = mask | ((1 as UInt[64]) << (i >> 1))
        i += 2
    var bits = mask & x
    var count: UInt[64] = 0
    while bits != 0:
        bits = bits >> 1
        count += 1
    return count
""")
        functions = graph("bitmap")
        assert list(functions[0][2].values()) == [words // 2 + 1] * 2, functions
        budget = costs(functions, {})[0][0]
        for mode in ("run", "jit"):
            output = subprocess.check_output([cli, mode, "--steps", str(budget), path,
                                              "bitmap", str(2**64 - 1)], timeout=10)
            assert int(output) == words // 2, output

    # All five loops in the loader's 40-record scan have global bounds.
    path.write_text("""from std import frames

function free(base: UInt[64], limit: UInt[64], used: Array[UInt[64], 80]) -> Option[Array[UInt[64], 10]]:
    return frames.free_ranges(base, limit, used)
""")
    functions = graph("free")
    assert sorted(functions[1][2].values()) == [41, 41, 246, 1681, 1681], functions
    automatic("free", functions)

    # The first scan cannot enter its body for Array[T, 0]. Its cursor
    # updates cannot supply bounds to either of the subsequent scans.
    path.write_text("""from std import frames

function empty():
    val records = array.fill(0 as UInt[64], 0)
    assert frames.free_ranges(0, 12288, records) == Some(Array::[UInt[64], 10](0, 12288, 0, 0, 0, 0, 0, 0, 0, 0))
""")
    functions = graph("empty")
    assert sorted(functions[1][2].values()) == [1, 1, 1, 1, 6], functions
    budget = automatic("empty", functions)
    for mode in ("run", "jit"):
        subprocess.run([cli, mode, "--steps", str(budget), path, "empty"],
                       check=True, stdout=subprocess.PIPE, timeout=10)

    # False comparisons cannot introduce a high bit. Keep it when the
    # condition can hold for even a single value at the end of the domain.
    template = """function bound(x: UInt[64]) -> Int:
    var bits: UInt[8] = 3
    if x < 0:
        bits = 255
    var i = 0
    while bits != 0:
        bits = bits & (bits - 1)
        i += 1
    return i

function widened(x: UInt[64], flag: Bool) -> Int:
    var n: UInt[64] = 0
    if flag:
        n = 1
    var bits: UInt[8] = 3
    if x < n:
        bits = 255
    var i = 0
    while bits != 0:
        bits = bits & (bits - 1)
        i += 1
    return i
"""
    for guard, x, count in (("x < 0", 0, 2), ("0 > x", 0, 2),
                            ("x > 18446744073709551615", 2**64-1, 2),
                            ("x >= 18446744073709551615", 2**64-1, 8),
                            ("x <= 0", 0, 8)):
        path.write_text(template.replace("x < 0", guard))
        functions = graph("bound")
        assert list(functions[0][2].values()) == [count+1], (guard, functions)
        budget = automatic("bound", functions)
        for mode in ("run", "jit"):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "bound", str(x)],
                                          timeout=10)
            assert int(out) == count, (guard, out)
    functions = graph("widened")
    assert list(functions[0][2].values()) == [9], functions
    budget = automatic("widened", functions)
    for flag, count in (("true", 8), ("false", 2)):
        out = subprocess.check_output([cli, "run", "--steps", str(budget), path,
                                       "widened", "0", flag], timeout=10)
        assert int(out) == count, (flag, out)

    path.write_text((examples / "last_nonzero.lsyn").read_text())
    functions = graph("last_nonzero")
    assert list(functions[0][2].values()) == [6], functions
    budget = automatic("check_search", graph("check_search"))
    for mode in ("run", "jit"):
        subprocess.run([cli, mode, "--steps", str(budget), path, "check_search"],
                       check=True, stdout=subprocess.PIPE, timeout=10)

    # A prior guard caps the initial value but does not make it exact.
    path.write_text("""function countdown(depth: UInt[64]) -> UInt[64]:
    if depth >= 5:
        return 0
    var i = depth
    var n: UInt[64] = 0
    while true:
        if i == 0:
            return n
        i -= 1
        n += 1

function byte(x: UInt[8]) -> Int:
    var i = x
    var n = 0
    while 0 != i:
        i -= 1
        n += 1
    return n

function repeated() -> UInt[64]:
    var n: UInt[64] = 0
    var depth: UInt[64] = 0
    while depth < 5:
        var i = depth
        while i != 0:
            n += 1
            i -= 1
        depth += 1
    return n

function unequal(depth: UInt[64]) -> UInt[64]:
    if depth > 12:
        return 0
    var i = depth
    var n: UInt[64] = 0
    while i > 2:
        i -= 3
        n += 1
    return n

function checked(depth: UInt[64]) -> UInt[64]:
    if depth >= 5:
        return 0
    var i = depth
    while i != 0:
        i -= 2
    return i

function wrapping(depth: Wrapping[UInt[8]]) -> Wrapping[UInt[8]]:
    var i = depth
    while i != 0:
        i -= 2
    return i

function signed(depth: Int[8]) -> Int[8]:
    var i = depth
    while i != 0:
        i -= 1
    return i

function arbitrary(depth: UInt[64]) -> UInt[64]:
    var i = depth
    while i != 0:
        i -= 1
    return i

function reset(depth: UInt[64], flag: Bool) -> UInt[64]:
    if depth > 3:
        return 0
    var i = depth
    while i != 0:
        if flag:
            i = depth
        else:
            i -= 1
    return i

function local(depth: UInt[64], again: Bool) -> UInt[64]:
    var n: UInt[64] = 0
    while again:
        if depth >= 5:
            break
        var i = depth
        while i != 0:
            n += 1
            i -= 1
    return n
""")
    for name, visits, cases in (
        ("countdown", [5], [([str(x)], x if x < 5 else 0) for x in (0, 1, 4, 5, 2**64-1)]),
        ("byte", [256], [(["0"], 0), (["255"], 255)]),
        ("repeated", [6, 25], [([], 10)]),
        ("unequal", [5], [([str(x)], x//3 if x <= 12 else 0) for x in range(14)]),
        ("checked", [3], [(["4"], 0), (["3"], None)]),
    ):
        functions = graph(name)
        assert list(functions[0][2].values()) == visits, functions
        budget = automatic(name, functions)
        for args, expected_value in cases:
            for mode in ("run", "jit"):
                p = subprocess.run([cli, mode, "--steps", str(budget), path, name, *args],
                                   capture_output=True, timeout=10)
                if expected_value is None:
                    assert p.returncode and b"E_OVERFLOW" in p.stderr, p
                else:
                    assert not p.returncode and int(p.stdout) == expected_value, p
    for name in ("wrapping", "signed", "arbitrary", "reset"):
        unsupported(name, b"unknown loop visit bound")
    local = graph("local")
    assert not local[0][2] and list(local[0][3].values()) == [5], local
    unsupported("local", b"unknown number of loop entries", b"5 visits per entry")

    # Each parent pass either contributes at most one unit of depth or
    # consumes it. A local bound alone cannot bound the number of entries.
    walk = """function walk(n: UInt[64]) -> Int:
    var depth: UInt[8] = 0
    var i: UInt[64] = 0
    var ticks = 0
    while i < n:
        if i < 5:
            depth += 1
        else:
            while depth != 0:
                ticks += 1
                depth -= 1
        i += 1
    return ticks
"""
    path.write_text(walk)
    functions = graph("walk")
    _, blocks, total, local, parents = functions[0]
    assert not total and list(local.values()) == [256], functions
    child, = local
    parent, = (i for i, (_, offset, edges, _) in blocks.items()
               if len(edges) == 2 and walk.startswith("while i < n", offset))
    assert parents == {child: parent}, functions
    unsupported("walk", b"total visits bounded by the enclosing loop")
    try:
        costs(functions, {})
    except CycleError:
        pass
    else:
        raise AssertionError("relative visits without an anchor")
    for n in (0, 1, 5, 6, 10, 255):
        budget = costs(functions, {"walk": {parent: n+1}})[0][0]
        for mode in ("run", "jit"):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path, "walk", str(n)],
                                          timeout=10)
            assert int(out) == (5 if n > 5 else 0)

    # Exhaust all eight-pass schedules of increments and countdowns.
    # The static parent tightens the total, even for many empty entries.
    schedule = """function schedule(actions: UInt[8]) -> Int:
    var depth: UInt[8] = 0
    var i = 0
    var bits = actions
    var ticks = 0
    while i < 8:
        if (bits & 1) != 0:
            depth += 1
        else:
            while depth != 0:
                depth -= 1
                ticks += 1
        bits = bits >> 1
        i += 1
    return ticks
"""
    calls = []
    for mask in range(256):
        count = depth = 0
        for bit in range(8):
            if mask & (1 << bit):
                depth += 1
            else:
                count += depth
                depth = 0
        calls.append(f"    assert schedule({mask}) == {count}")
    verify_batch([schedule], calls, {"schedule": [9, 9]})

    # A copied counter retained across the child is not its final value.
    stale = walk.replace("while depth != 0:", "val old = depth\n            while depth != 0:")
    stale = stale.replace("depth -= 1", "depth -= 1\n            depth = old")
    for source in (
        stale, walk.replace("UInt[8] = 0", "UInt[8] = 2"),
        walk.replace("depth += 1", "depth += 2"),
        walk.replace("depth += 1", "depth += 1\n            depth += 1"),
        walk.replace("while depth != 0:", "depth += 1\n            while depth != 0:"),
        walk.replace("depth -= 1", "depth -= 1\n            depth += 1"),
        walk.replace("depth -= 1", "depth -= 1\n            depth = 7"),
    ):
        path.write_text(source)
        functions = graph("walk")
        assert functions[0][3] and not functions[0][4], (source, functions)
        try:
            costs(functions, {"walk": {parent: 11}})
        except CycleError:
            pass
        else:
            raise AssertionError(("unsound relative visit bound", source))

    # Clearing and shifting are distinct measures. Alternating both on
    # 255 needs eight clears and seven shifts, not just eight passes.
    path.write_text("""function sparse(input: UInt[8]) -> Int:
    var bits = input & 133
    var i = 0
    while bits != 0:
        bits = (bits - 1) & bits
        i += 1
    return i

function mixed() -> Int:
    var bits: UInt[8] = 255
    var i = 0
    while bits != 0:
        if (bits & 1) != 0:
            bits = bits & (bits - 1)
        else:
            bits = bits >> 1
        i += 1
    return i

function guarded(input: UInt[8], keep: UInt[8]) -> Int:
    var bits = input
    var i = 0
    while true:
        val next = bits & keep
        if next == bits:
            break
        bits = next
        i += 1
    return i

function wrong(input: UInt[8]) -> Int:
    var bits = input
    var i = 0
    while bits != 0:
        bits = bits & (bits - 2)
        i += 1
    return i

function unchanged(input: UInt[8]) -> UInt[8]:
    var bits = input
    while bits != 0:
        bits = bits & 7
    return bits

function bypass(input: UInt[8], skip: Bool) -> UInt[8]:
    var bits = input
    while bits != 0:
        if skip:
            continue
        bits = bits & (bits - 1)
    return bits

function stale(input: UInt[8]) -> UInt[8]:
    var bits = input
    while bits != 0:
        bits = bits & (input - 1)
    return bits

function reset(input: UInt[8]) -> UInt[8]:
    var bits = input
    while true:
        val old = bits
        bits = bits & 7
        if old == bits:
            break
        bits = input
    return bits

function toggled(input: UInt[8]) -> UInt[8]:
    var bits = input
    while true:
        val old = bits
        bits = ~bits
        if bits == old:
            break
    return bits

function inverted(input: UInt[8]) -> UInt[8]:
    var bits = input
    while true:
        val old = bits
        bits = bits & 7
        if bits != old:
            break
    return bits
function tail(mask: UInt[8]) -> Int:
    var bits = mask
    var i = 0
    while true:
        val old = bits
        if bits != 0:
            bits = bits & (bits - 1)
        var j = 0
        while j < 3:
            j += 1
            i += 1
        if bits == old:
            break
    return i
""")
    for name, visits, args, expected_value in (
        ("sparse", [4], ["255"], 3), ("mixed", [16], [], 15),
        ("guarded", [9], ["255", "7"], 1), ("guarded", [9], ["7", "7"], 0),
        # The unchanged final pass also enters the nested loop.
        ("tail", [9, 36], ["255"], 27), ("tail", [9, 36], ["0"], 3),
    ):
        functions = graph(name)
        assert list(functions[0][2].values()) == visits, functions
        budget = automatic(name, functions)
        for mode in ("run", "jit"):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path, name, *args],
                                          timeout=10)
            assert int(out) == expected_value, (name, args, out)
    for name in ("wrong", "unchanged", "bypass", "stale", "reset", "toggled", "inverted"):
        unsupported(name, b"unknown loop visit bound")

    for first in range(0, 256, 64):
        definitions, calls, expected = [], [], {}
        for value in range(first, first+64):
            name = f"clear{value}"
            count = bin(value).count("1")
            definitions.append(f"""function {name}() -> Int:
    var bits: UInt[8] = {value}
    var n = 0
    while true:
        if bits == 0:
            return n
        bits = bits & (bits - 1)
        n += 1
""")
            calls.append(f"    assert {name}() == {count}")
            expected[name] = [count+1]
        verify_batch(definitions, calls, expected)

    # Exhaust all byte values, including zero and shifts beyond the width.
    for step, guard in [(1, "bits != 0"), (3, "0 != bits"), (8, "bits > 0"), (9, "0 < bits")]:
        for first in range(0, 256, 64):
            definitions, calls, expected = [], [], {}
            for value in range(first, first + 64):
                name = f"shift{value}"
                bits, count = value, 0
                while bits:
                    count += 1
                    bits >>= step
                definitions.append(f"""function {name}() -> UInt[8]:
    var bits: UInt[8] = {value}
    var n: UInt[8] = 0
    while {guard}:
        bits = bits >> {step}
        n += 1
    return n
""")
                calls.append(f"    assert {name}() == {count}")
                expected[name] = [count + 1]
            verify_batch(definitions, calls, expected)

    # An upper bound is sound only when the guard cannot stay true with
    # a failed comparison. Evaluate both parenthesizations independently.
    operators = {"and": operator.and_, "or": operator.or_}
    flags = list(product((False, True), repeat=2))
    for pos, x, y, left in product(range(3), operators, operators, (False, True)):
        terms = ["a", "b"]
        terms.insert(pos, "i < 9")
        p, q, r = terms
        expr = f"({p} {x} {q}) {y} {r}" if left else f"{p} {x} ({q} {y} {r})"

        def guard(a, b, test):
            values = [a, b]
            values.insert(pos, test)
            l, m, n = values
            if left:
                return operators[y](operators[x](l, m), n)
            return operators[x](l, operators[y](m, n))

        path.write_text(f"""function compound(a: Bool, b: Bool) -> Int:
    var i = 0
    while {expr}:
        i += 2
    return i
""")
        functions = graph("compound")
        required = not any(guard(a, b, False) for a, b in flags)
        assert list(functions[0][2].values()) == ([6] if required else []), (expr, functions)
        if required:
            budget = costs(functions, {})[0][0]
            for a, b in flags:
                for mode in ("run", "jit"):
                    out = subprocess.check_output([cli, mode, "--steps", str(budget), path,
                                                   "compound", str(a).lower(), str(b).lower()], timeout=10)
                    assert int(out) == (10 if guard(a, b, True) else 0), (expr, a, b, out)

        # Mirror the test as an early exit. It must hold on every
        # assignment once the counter reaches its limit, even across joins.
        for stop in (expr.replace("i < 9", "i >= 9"), f"not ({expr})"):
            path.write_text(f"""function guarded(a: Bool, b: Bool) -> Int:
    var i = 0
    while true:
        if {stop}:
            break
        i += 2
    return i
""")
            functions = graph("guarded")
            inverted = stop.startswith("not")
            bounded = required if inverted else all(guard(a, b, True) for a, b in flags)
            assert list(functions[0][2].values()) == ([6] if bounded else []), (stop, functions)
            if bounded:
                budget = automatic("guarded", functions)
                for a, b in flags:
                    breaks = not guard(a, b, True) if inverted else guard(a, b, False)
                    out = subprocess.check_output([cli, "run", "--steps", str(budget), path,
                                                   "guarded", str(a).lower(), str(b).lower()], timeout=10)
                    assert int(out) == (0 if breaks else 10), (stop, a, b, out)

    path.write_text("""function triangle(flag: Bool) -> Int:
    var i = 0
    while flag and i < 10:
        var j = 0
        while j < i and flag:
            j += 2
        i += 2
    return i

function shift(flag: Bool, input: UInt[8]) -> UInt[8]:
    var bits = input
    while flag and bits != 0:
        bits = bits >> 2
    return bits

function bypass(flag: Bool) -> Int:
    var i = 0
    while i < 9 and flag:
        if flag:
            continue
        i += 1
    return i

function unknown(flag: Bool, n: Int) -> Int:
    var i = 0
    while i < n:
        var j = 0
        while flag and j < 5:
            j += 1
        i += 1
    return i
""")
    for name, total, local in [("triangle", [6, 15], []), ("shift", [5], []),
                               ("bypass", [], []), ("unknown", [], [6])]:
        functions = graph(name)
        assert list(functions[0][2].values()) == total, functions
        assert list(functions[0][3].values()) == local, functions

    # A mandatory early exit is another form of the same guard. Check
    # every polarity and operand order, including a final empty pass.
    definitions, calls, expected = [], [], {}
    for direction, reverse, inclusive, limit, action in product(
            (-1, 1), (False, True), (False, True), (-1, 0, 7, 8), ("break", "return i")):
        name = f"exit_{len(expected)}"
        op = ">" if (direction > 0) != reverse else "<"
        op += "=" if inclusive else ""
        stop = limit * direction
        guard = f"{stop} {op} i" if reverse else f"i {op} {stop}"
        update = "+" if direction > 0 else "-"
        count = len(range(0, limit + int(not inclusive), 2))
        expected[name] = [count+1]
        definitions.append(f"""function {name}() -> Int:
    var i = 0
    while true:
        if {guard}:
            {action}
        i {update}= 2
    return i
""")
        calls.append(f"    assert {name}() == {direction * count * 2}")
    verify_batch(definitions, calls, expected)

    path.write_text("""function countdown() -> Int:
    var i = 12
    while true:
        if 3 >= i:
            return i
        i -= 2
    return i

function shift(input: UInt[8]) -> Int:
    var bits = input
    var i = 0
    while true:
        if bits == 0:
            break
        bits = bits >> 2
        i += 1
    return i

function skipped(flag: Bool) -> Int:
    var i = 0
    while true:
        if flag:
            i += 1
            continue
        if i >= 10:
            break
        i += 1
    return i

function early(flag: Bool) -> Int:
    var i = 0
    while true:
        if flag or i >= 10:
            break
        i += 1
    return i

function late() -> Int:
    var i = 0
    while true:
        var j = 0
        while j < 5:
            j += 1
        if i >= 10:
            break
        i += 1
    return i

function nested() -> Int:
    var i = 0
    var n = 0
    while true:
        if i >= 10:
            break
        var j = 0
        while true:
            if j >= i:
                break
            j += 1
            n += 1
        i += 1
    return n

function missed(flag: Bool) -> Int:
    var i = 0
    while true:
        if flag and i >= 10:
            break
        i += 1
    return i

function stalled(flag: Bool) -> Int:
    var i = 0
    while true:
        if i >= 10:
            break
        if flag:
            continue
        i += 1
    return i

function repeat() -> Int:
    var i = 0
    while true:
        if i >= 10:
            break
        i += 1
        i = 0
    return i

function negated() -> Int:
    var i = 0
    while true:
        if not (i < 9):
            break
        i += 2
    return i

function shrink() -> Int:
    var low = 0
    var high = 20
    while true:
        if low >= high:
            break
        low += 1
        high -= 1
    return low

function unsafe_join(flag: Bool) -> Int:
    var i = 0
    while true:
        var stop = i >= 10
        if flag:
            stop = false
        if stop:
            break
        i += 1
    return i
""")
    for name, visits, args, expected_value in (
        ("countdown", [6], [], 2), ("negated", [6], [], 10), ("shrink", [11], [], 10),
        ("shift", [5], ["255"], 4), ("nested", [11, 55], [], 45),
        ("early", [11], ["false"], 10), ("early", [11], ["true"], 0),
    ):
        functions = graph(name)
        assert list(functions[0][2].values()) == visits, functions
        budget = automatic(name, functions)
        for mode in ("run", "jit"):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path, name, *args],
                                          timeout=10)
            assert int(out) == expected_value, (name, args, out)
    for name in ("skipped", "stalled", "repeat", "missed", "unsafe_join", "late"):
        functions = graph(name)
        assert not functions[0][2], functions
        # The nested loop precedes the exit test and runs on the final
        # pass as well. A per-entry estimate is still available.
        assert list(functions[0][3].values()) == ([6] if name == "late" else []), functions
        unsupported(name, b"unknown loop visit bound", b"while true")

    path.write_text((examples / "significant_bytes.lsyn").read_text())
    functions = graph("significant_bytes")
    assert list(functions[0][2].values()) == [9], functions
    budget = automatic("significant_bytes", functions)
    for mode in ("run", "jit"):
        for value in (0, 1, 255, 256, 65536, 2**64-1):
            out = subprocess.check_output([cli, mode, "--steps", str(budget), path,
                                           "significant_bytes", str(value)], timeout=10)
            assert int(out) == (value.bit_length()+7)//8

    # Correlated updates: the two smallest independent advances can both
    # be zero, even though no real path leaves both endpoints unchanged.
    profiles = [((1, 0), (0, 1)), ((0, 3), (2, 0)), ((2, 1), (1, 3)), ((4, 0), (1, 2))]

    def move(left, right):
        return "\n".join(line for line in (f"            lo += {left}" if left else "",
                                           f"            hi -= {right}" if right else "") if line)

    for ty, start in [("Int", -5), ("Int[8]", -5), ("UInt[64]", 20)]:
        definitions, calls, expected = [], [], {}
        for gap, inclusive, reverse, paths in product((-1, 0, 1, 6, 11), (False, True), (False, True), profiles):
            name = f"interval{len(expected)}"
            op = (">" if reverse else "<") + ("=" if inclusive else "")
            guard = f"hi {op} lo" if reverse else f"lo {op} hi"
            definitions.append(f"""function {name}(flag: Bool) -> Int:
    var lo: {ty} = {start}
    var hi: {ty} = {start + gap}
    var count = 0
    while {guard}:
        if flag:
{move(*paths[0])}
        else:
{move(*paths[1])}
        count += 1
    return count
""")
            counts = []
            for flag, (left, right) in zip(("true", "false"), paths):
                lo, hi, count = start, start + gap, 0
                while lo < hi or (inclusive and lo == hi):
                    lo += left
                    hi -= right
                    count += 1
                counts.append(count)
                calls.append(f"    assert {name}({flag}) == {count}")
            expected[name] = [max(counts) + 1]
        verify_batch(definitions, calls, expected)

    path.write_text("""function scan(back: Bool, enabled: Bool) -> Int:
    var lo = 0
    var hi = 10
    while enabled and lo < hi:
        if back:
            hi -= 2
        else:
            lo += 2
    return hi - lo

function nested_interval(back: Bool) -> Int:
    var i = 0
    while i < 3:
        var lo = 0
        var hi = 10
        while lo < hi:
            if back:
                hi -= 2
            else:
                lo += 2
        i += 1
    return i
""")
    assert list(graph("scan")[0][2].values()) == [6]
    assert list(graph("nested_interval")[0][2].values()) == [4, 18]

    for ty, guard, update in [
        ("Int", "lo < hi", "continue"),
        ("Int", "lo < hi", "hi += 1"),
        ("Int", "lo < hi", "lo = 0"),
        ("Int", "lo < hi", "lo += -1"),
        ("Int", "lo < hi", "hi = lo"),
        ("Int", "lo != hi", "lo += 2"),
        ("Int", "lo < hi or flag", "lo += 2"),
        ("Wrapping[UInt[8]]", "lo < hi", "lo += 2"),
    ]:
        path.write_text(f"""function rejected(flag: Bool) -> Int:
    var lo: {ty} = 0
    var hi: {ty} = 9
    while {guard}:
        if flag:
            {update}
        else:
            hi -= 2
    return 0
""")
        functions = graph("rejected")
        assert not functions[0][2] and not functions[0][3], (ty, guard, update, functions)

    # The highest seed can arrive on a later predecessor. Combined
    # advances larger than UInt[64] must not wrap during the analysis.
    path.write_text("""function joins(n: UInt[64], back: Bool, flag: Bool) -> UInt[64]:
    var i: UInt[64] = 0
    var first: UInt[64] = 0
    var end: UInt[64] = 0
    while i < 80:
        if i >= n:
            first = i
        end = i + 2
        i += 2
    if flag:
        end = 100
    i = first
    var count: UInt[64] = 0
    while i < end:
        if back:
            end -= 2
        else:
            i += 2
        count += 1
    return count

function check(back: Bool) -> UInt[64]:
    var lo: UInt[64] = 0
    var hi: UInt[64] = 18446744073709551615
    while lo < hi:
        if back:
            lo += 18446744073709551615
            hi -= 18446744073709551615
        else:
            hi -= 18446744073709551615
    return hi
""")
    for name, visits, args, value in [
        ("joins", [41, 51], ["80", "true", "true"], 50),
        ("joins", [41, 51], ["80", "false", "false"], 40),
        ("check", [2], ["true"], 0),
    ]:
        functions = graph(name)
        assert list(functions[0][2].values()) == visits, functions
        budget = costs(functions, {})[0][0]
        for mode in ("run", "jit"):
            output = subprocess.check_output([cli, mode, "--steps", str(budget), path,
                                              name, *args], timeout=10)
            assert int(output) == value, output


if sys.argv[2:] not in ([], ["graph"], ["loops"]):
    sys.exit("usage: cli_step_graph.py CLI [graph|loops]")

with tempfile.TemporaryDirectory() as work:
    path = Path(work) / "cost.lsyn"
    def graph(name):
        return read_graph(subprocess.check_output([cli, "step-graph", path, name], text=True, timeout=10))

    def automatic(name, functions):
        totals, depths = costs(functions, {})
        output = subprocess.check_output([cli, "step-bound", path, name], text=True, timeout=10)
        assert output == f"steps\t{totals[0]}\ncall_depth\t{depths[0]}\n", output
        return totals[0]

    def unsupported(name, *messages, source=path):
        p = subprocess.run([cli, "step-bound", source, name], capture_output=True, timeout=10)
        assert p.returncode and not p.stdout and b"error[E_STEP_BOUND]" in p.stderr, p
        for message in messages:
            assert message in p.stderr, p

    if sys.argv[2:] != ["loops"]:
        check_graph()
    if sys.argv[2:] != ["graph"]:
        check_loops()
    if sys.argv[2:] == ["loops"]:
        sys.exit(0)

    path.write_text("""function inc(x: Int) -> Int:
    return x + 1

function side(x: Int) -> Int:
    return inc(inc(x))

function top(x: Int) -> Int:
    if x == 0:
        return side(x)
    return inc(x)

function mutual(x: Int) -> Int:
    if x == 0:
        return x
    return other(x - 1)

function other(x: Int) -> Int:
    return mutual(x)

@entry
function main():
    assert top(0) == 2
""")
    unsupported("mutual", b"recursive call to mutual", b"return mutual(x)")
    assert automatic("top", graph("top")) == 11
    automatic("main", graph("main"))
    entry = subprocess.check_output([cli, "step-bound", path, "main"], timeout=10)
    assert b"call_depth\t4\n" in entry
    main = Path(work) / "main.lsyn"
    path.rename(main)
    for args in ([], [main], [work], [work, "main"]):
        assert subprocess.check_output([cli, "step-bound", *args], cwd=work, timeout=10) == entry
    main.write_text("assert 2 == 2\n")
    output = subprocess.check_output([cli, "step-bound", main], timeout=10)
    assert b"call_depth\t1\n" in output

# Use the actual assembly setup, including the call shared with SMP.
# A one-unit excess in either dimension must fail before emitting objects.
bound = check(cli)
# Even charging every explicit assembly allocation once (including
# mutually exclusive paths) must fit the non-Syntrel part of each stack.
sources = "start.S tasks.S elf.S smp.S parallel.S parallel_timer.S continuation.inc sv39.inc"
asm = "\n".join((build_elf.SRC / name).read_text() for name in sources.split())
constants = dict(re.findall(r"\.equ\s+(\w+),\s*(\d+)\b", asm))
frames = re.findall(r"addi\s+sp,\s*sp,\s*-(\w+)", asm)
limit = build_elf.KERNEL_STACK_BYTES
assert 32 + sum(int(constants.get(x, x)) for x in frames) <= 16384 - limit
frame_report = "stack_frame_bytes\t1024\n"
depth_report = frame_report + "stack_machine_depth\t12\n"
stack_report = depth_report + "stack_path_bytes\t10240\n"
assert build_elf.verify_stack("boot", stack_report + f"stack_reserve_bytes\t{limit}") == limit
for report in [frame_report, frame_report + f"stack_reserve_bytes\t{limit}", stack_report,
               depth_report + f"stack_reserve_bytes\t{limit}",
               depth_report + f"stack_path_bytes\t10256\nstack_reserve_bytes\t{limit + 16}",
               stack_report + "stack_reserve_bytes\t0", stack_report + f"stack_reserve_bytes\t{limit - 16}",
               stack_report + f"stack_reserve_bytes\t{limit + 16}"]:
    try:
        build_elf.verify_stack("boot", report)
    except ValueError as exc:
        assert "boot: " in str(exc)
    else:
        raise AssertionError(report)

# An unknown bound must fail even if another field claims a finite reserve.
for reason, origin, chain in [("recursive call", "ir", "ABI -> boot -> loop -> loop"),
                              ("indirect call", "ir", "ABI -> boot -> apply"),
                              ("invalid stack size table", "object", "")]:
    report = stack_report + f"stack_reserve_bytes\t{limit}\nstack_unknown\t{reason}\nstack_unknown_origin\t{origin}"
    if chain:
        report += f"\nstack_unknown_path\t{chain}"
    try:
        build_elf.verify_stack("boot", report)
    except ValueError as exc:
        assert str(exc) == f"boot: unknown stack reserve ({origin}): {reason}" + ("\n  " + chain if chain else "")
    else:
        raise AssertionError(report)

# Include the winning chain and both guard frames only on a budget error.
over = (depth_report + "stack_path_bytes\t10256\n" + f"stack_reserve_bytes\t{limit + 16}\n"
        "stack_path_origin\tir\nstack_path\tABI (16 B)" + " -> work (1024 B max)" * 10)
try:
    build_elf.verify_stack("boot", over)
except ValueError as exc:
    assert "ir path (10256 B): ABI (16 B) -> work" in str(exc)
    assert "guard: 2 x 1024 B" in str(exc) and "max = largest frame" in str(exc)
else:
    raise AssertionError(over)

assembly = (build_elf.SRC / "elf.S").read_text()
_, depth, budget, levels = build_elf.loader_budget(cli)
report = f"steps\t{budget}\ncall_depth\t{levels}\n"
assert build_elf.verify_loader_budget(report, assembly) == (budget, levels, budget, levels)
for invalid, code in [
    (f"steps\t{budget + 1}\ncall_depth\t{levels}\n", assembly),
    (f"steps\t{budget}\ncall_depth\t{levels + 1}\n", assembly),
    ("steps\t0\ncall_depth\t1\n", assembly),
    ("steps\t1\n", assembly),
    (report, assembly.replace("call syntrel_entry_stack_as_validate", "call other")),
    (report, assembly + "\ncall syntrel_entry_stack_as_validate\n"),
]:
    try:
        build_elf.verify_loader_budget(invalid, code)
    except ValueError:
        pass
    else:
        raise AssertionError(invalid)

with tempfile.TemporaryDirectory() as work:
    real = build_elf.SRC
    try:
        build_elf.SRC = Path(work)
        (build_elf.SRC / "loader.lsyn").write_bytes((real / "loader.lsyn").read_bytes())
        out = build_elf.SRC / "out"
        for steps, calls in [(bound-1, levels), (budget, depth-1)]:
            limited = assembly.replace(f"li a4, {budget}", f"li a4, {steps}")
            limited = limited.replace(f"li a5, {levels}", f"li a5, {calls}")
            (build_elf.SRC / "elf.S").write_text(limited)
            try:
                build_elf.build(out, real / "sum.lsyn", real / "squares.lsyn", cli)
            except ValueError as exc:
                assert "exceeds kernel limits" in str(exc) and not out.exists(), exc
            else:
                raise AssertionError((steps, calls))
    finally:
        build_elf.SRC = real

# Compare coverage with the functions actually selected by each build.
for smp, groups in [(False, build_elf.KERNEL), (True, build_elf.SMP_KERNEL)]:
    names = {fn for functions in groups.values() for fn in functions}
    names.update({"parallel_row", "watchdog"} if smp else {"process_row"})
    budgets = build_elf.kernel_budgets(cli, smp, results=True)
    assert set(budgets) == names, budgets
    if smp:
        assert budgets["parallel_console"][2:] == (16777216, 16)
    else:
        assert budgets["report_slots"][2:] == (1048576, 16)
    for fn, (steps, calls, budget, levels) in budgets.items():
        assert 0 < steps <= budget and 0 < calls <= levels, fn
    assert budgets["console_input"][2:] == (4096, 16)
    assert budgets["dispatch"][2:] == (4096, 16)

# Exercise the real call-site matching with a lower step limit, and a
# clobbered argument between the setup and the call on the SMP path.
for smp, source, marker, replacement, name in [
    (True, "tasks.S", "li a4, 16777216", "li a4, 1", "tasks.parallel_console"),
    (False, "tasks.S", "li a4, 1048576\n    li a5, 16\n    call syntrel_entry_stack_as_report_slots",
     "li a4, 1\n    li a5, 16\n    call syntrel_entry_stack_as_report_slots", "tasks.report_slots"),
    (False, "tasks.S", "li a4, 8192", "li a4, 1", "tasks.schedule"),
    (True, "smp.S", "call syntrel_entry_stack_as_receive_job",
     "li a5, 0\n    call syntrel_entry_stack_as_receive_job", "ipi.receive_job"),
]:
    with tempfile.TemporaryDirectory() as work:
        real = build_elf.SRC
        try:
            build_elf.SRC = Path(work)
            for item in real.iterdir():
                if item.suffix in (".S", ".inc", ".lsyn"):
                    (build_elf.SRC / item.name).write_bytes(item.read_bytes())
            site = build_elf.SRC / source
            site.write_text(site.read_text().replace(marker, replacement))
            try:
                build_elf.kernel_budgets(cli, smp)
            except ValueError as exc:
                assert name in str(exc), exc
            else:
                raise AssertionError(name)
        finally:
            build_elf.SRC = real

# Instrument only the MMIO operations of the actual put_byte body. A
# one-read ready pulse detects any extra read after the device is ready.
with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "poll.lsyn"
    driver = (build_elf.SRC.parents[2] / "stdlib/std/riscv_virt.lsyn").read_text()
    body = driver.split("public function put_byte(", 1)[1].split("    effects [io]\n", 1)[1].split("\n\n", 1)[0]
    body = body.replace("line_status()", "sample(inout reads, ready)")
    body = body.replace("transmit(value)", "writes += 1")
    src.write_text("""function sample(inout reads: UInt[64], ready: UInt[64]) -> UInt[8]:
    reads += 1
    if reads == ready:
        return 32
    return 0

function poll(inout reads: UInt[64], inout writes: UInt[64], ready: UInt[64]) -> Bool:
""" + body + """

function verify() -> UInt[64]:
    var ready: UInt[64] = 0
    while ready <= 257:
        var reads: UInt[64] = 0
        var writes: UInt[64] = 0
        val success = poll(inout reads, inout writes, ready)
        if ready == 0 or ready == 257:
            if success or reads != 256 or writes != 0:
                return ready
        elif not success or reads != ready or writes != 1:
            return ready
        ready += 1
    return ready
""")
    for mode in ("run", "jit"):
        result = subprocess.check_output([cli, mode, "--steps", "3000000", src, "verify"], timeout=15)
        assert int(result) == 258, result

    # Exercise every retry budget with the real loop and a counted syscall.
    # No progress, readiness on the last attempt and short writes must all
    # consume exactly the documented number of calls.
    body = driver.split("public function user_write_retry(", 1)[1].split("    effects [io]\n", 1)[1].split("\n\n", 1)[0]
    body = body.replace("user_write(data, count)", "sample(inout calls, ready, accepted)")
    src.write_text("""function sample(inout calls: UInt[64], ready: UInt[64], accepted: UInt[64]) -> UInt[64]:
    calls += 1
    if calls == ready:
        return accepted
    return 0

function retry(count: UInt[64], retries: UInt[8], ready: UInt[64], accepted: UInt[64], inout calls: UInt[64]) -> UInt[64]:
""" + body + """

function verify() -> UInt[64]:
    var passed: UInt[64] = 0
    var n: UInt[64] = 0
    while n < 256:
        val budget = (n & 255) as UInt[8]
        var calls: UInt[64] = 0
        if retry(0, budget, 1, 1, inout calls) != 0 or calls != 0:
            return passed
        if retry(65, budget, 1, 1, inout calls) != 0 or calls != 0:
            return passed
        if retry(64, budget, n + 2, 64, inout calls) != 0 or calls != n + 1:
            return passed
        calls = 0
        if retry(64, budget, n + 1, 64, inout calls) != 64 or calls != n + 1:
            return passed
        calls = 0
        if retry(64, budget, 1, 17, inout calls) != 17 or calls != 1:
            return passed
        passed += 5
        n += 1
    return passed
""")
    for mode in ("run", "jit"):
        result = subprocess.check_output([cli, mode, "--steps", "5000000", src, "verify"], timeout=15)
        assert int(result) == 256 * 5, result
