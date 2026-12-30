"""Task lookup, standalone examples and collection algorithms across backends."""
from collections import Counter
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib

cli = Path(sys.argv[1]).resolve()
recipes = Path(__file__).resolve().parents[2] / "examples/recipes"


def run(*args, status=0):
    p = subprocess.run([cli, *args], cwd=work, capture_output=True, text=True, timeout=30)
    assert p.returncode == status, (args, p)
    return p


def check(code, *flags):
    source.write_text(code)
    run("start", *flags, source)
    run("start-jit", *flags, source)
    run("build", "-O2", *flags, source, app)
    subprocess.run([app], cwd=work, check=True, timeout=20)


with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "main.lsyn"
    app = Path(work) / "app"
    source.write_text("invalid project content\n")
    rows = run("find", "--tsv").stdout.splitlines()
    examples = {row.split("\t")[1] for row in rows if row.endswith(" [example]")}
    assert examples
    bodies = {}
    for path in recipes.glob("*.lsyn"):
        symbol, _, empty, body = path.read_text().split("\n", 3)
        assert not empty and symbol.startswith("# ")
        name = symbol[2:]
        assert name not in bodies
        bodies[name] = body
        assert run("find", "--example", name).stdout == body
    assert bodies.keys() == examples
    for term, name in [("УДАЛИТЬ ДУБЛИКАТЫ ИЗ СПИСКА", "std.collections.unique"),
                       ("remove duplicates by key", "std.collections.unique_by"),
                       ("посчитать частоту слов", "std.collections.frequencies"),
                       ("count occurrences by key", "std.collections.frequencies_by"),
                       ("сгруппировать по ключу", "std.collections.group_by"),
                       ("group by key", "std.collections.group_by"),
                       ("ограничить число групп", "std.collections.group_by_bounded"),
                       ("bounded grouping", "std.collections.group_by_bounded"),
                       ("таблица tsv", "std.csv.separator"),
                       ("custom delimiter", "std.csv.separator"),
                       ("экспорт таблицы", "std.csv.serialize"),
                       ("export records", "std.csv.serialize"),
                       ("csv в структуру", "std.csv.typed_rows"),
                       ("typed csv", "std.csv.typed_rows"),
                       ("столбцы по имени", "std.csv.named_rows"),
                       ("named columns", "std.csv.named_rows"),
                       ("прочитать csv", "std.csv.rows"),
                       ("streaming quoted fields", "std.csv.rows"),
                       ("контрольная сумма", "std.checksum.crc32"),
                       ("crc-32 checksum", "std.checksum.crc32"),
                       ("соединить два списка в пары", "std.list.zip_exact"),
                       ("strict zip", "std.list.zip_exact"),
                       ("собрать структуры из двух списков", "std.list.zip_with"),
                       ("validate paired columns", "std.list.try_zip_with"),
                       ("сопоставить записи по ключу", "std.collections.join_by"),
                       ("составной ключ", "std.collections.join_by"),
                       ("combine tables by key", "std.collections.join_with"),
                       ("validate joined rows", "std.collections.try_join_with"),
                       ("один ко многим", "std.collections.group_join"),
                       ("group join with constructor", "std.collections.group_join_with"),
                       ("validate groups after join", "std.collections.try_group_join_with"),
                       ("свёртка по ключу", "std.collections.fold_by"),
                       ("aggregate by key", "std.collections.fold_by"),
                       ("validate grouped totals", "std.collections.try_fold_by"),
                       ("диапазон ключей", "std.collections.Index.range"),
                       ("последние события", "std.collections.Index.reversed"),
                       ("действующую версию", "std.collections.Index.floor"),
                       ("next scheduled event", "std.collections.Index.ceiling"),
                       ("ordered index range", "std.collections.Index.range"),
                       ("кольцевая очередь", "std.ring.queue"),
                       ("интерфейс агента", "std.ui.window"),
                       ("локальное приложение", "std.ui.dialog"),
                       ("typed submit event", "std.ui.dialog"),
                       ("offline html", "std.ui.window"),
                       ("bounded fifo", "std.ring.queue"),
                       ("бинарный поиск", "std.list.binary_search"),
                       ("resolve relative link", "std.uri.resolve")]:
        result = run("find", "--tsv", term).stdout
        assert result == run("find", "--tsv", *term.split()).stdout
        assert name in result and " [example]" in result
        assert run("find", "--example", term).stdout == bodies[name]
        assert run("find", "--example", *term.split()).stdout == bodies[name]
    assert run("find", "--example", "unique").stdout == bodies["std.collections.unique"]
    for term in ("remove duplicates", "xyz_missing", "coap"):
        p = run("find", "--example", term, status=1)
        assert not p.stdout and "E_ARGUMENT" in p.stderr
    for args in [("--tsv", "  "), ("--example",), ("--example", "--tsv")]:
        assert not run("find", *args, status=2).stdout
    assert source.read_text() == "invalid project content\n"

    for body in bodies.values():
        check(body)

    check((Path(__file__).parent / "fixtures/tuple_order.lsyn").read_text())
    for expr, detail in [('(1, (2, true)) < (2, (2, false))', 'found Bool'),
                         ('(1, [1]) > (1, [2])', 'found List[Int]'),
                         ('(1, "b") >= (1, 2)', 'expected (Int, Text)')]:
        source.write_text(f"assert {expr}\n")
        error = run("check", source, status=1).stderr
        assert "E_TYPE" in error and detail in error, error

    check((Path(__file__).parent / "fixtures/join_lists.lsyn").read_text())
    check((Path(__file__).parent / "fixtures/index_reverse.lsyn").read_text())
    check("""from std.collections import Index
from std.list import collect_up_to
var table: Index[Int, Int] = Index()
for i in range(0, 1024):
    assert table.insert(2 * i, i)
var remaining = 1024
for (k, v) in table.reversed():
    remaining -= 1
    assert k == 2 * remaining and v == remaining
assert remaining == 0
for j in range(0, 200):
    val i = 1010 + j % 12
    assert table.floor(i * 2 + 1) == Some((i * 2, i))
    assert table.ceiling(i * 2 - 1) == Some((i * 2, i))
    assert collect_up_to(table.before_key(2 * i + 1).reversed(), 1) == [(2 * i, i)]
""", "--steps", "1000000", "--list-elements", "64", "--list-work-bytes", "8388608")
    # Compare against a sorted Python list after out-of-order inserts and removals.
    ids = [(i * 73 + 19) % 521 for i in range(400)]
    keys = sorted(set(ids) - set(ids[::3]))
    check(f"""from std.collections import Index
from std.list import collect
from std import iter
var ix: Index[Int, Int] = Index()
for i in {ids}:
    assert ix.insert(i, i)
for i in {ids[::3]}:
    assert ix.remove(i) == Some(i)
assert collect(iter.map(ix.reversed(), row => row[0])) == {keys[::-1]}
assert collect(iter.map(ix.range(68, 440).reversed(), row => row[1])) == {[k for k in reversed(keys) if 68 <= k < 440]}
""")
    check((Path(__file__).parent / "fixtures/index_cursor.lsyn").read_text())
    source.write_text("""from std.collections import Index
var rows: Index[Int, Result[Int, Bool]] = Index()
ignore rows.put(1, Ok(9))
for (k, v) in rows.range(0, 3):
    assert k == 1
ignore rows
""")
    assert "E_MUST_USE" in run("check", source, status=1).stderr
    # The full directory is larger than any allowed single list of entries.
    check("""from std.collections import Index
from std.list import collect_up_to
from std import iter
var rows: Index[Int, Int] = Index()
for i in range(0, 1024):
    assert rows.insert(i * 2, i)
var n = 0
for (k, v) in rows:
    assert v == n and k == 2 * n
    n += 1
assert n == 1024
assert collect_up_to(rows.from_key(1981), 2) == [(1982, 991), (1984, 992)]
assert iter.fold(rows.range(255, 512), 0, (a, row) => a + row[1]) == 24512
""", "--list-elements", "64", "--list-work-bytes", "8388608")
    # Repeated seeks near the end must not walk the prefix each time.
    check("""from std.collections import Index
from std.list import collect_up_to
var table: Index[Int, Int] = Index()
for i in range(0, 512):
    assert table.insert(2 * i, i)
for j in range(0, 300):
    val i = 500 + j % 12
    assert collect_up_to(table.from_key(2 * i - 1), 1) == [(2 * i, i)]
""", "--list-elements", "64", "--steps", "500000")
    check((Path(__file__).parent / "fixtures/fold_by.lsyn").read_text())
    # No transient 65th entry when inserting into a full page.
    check("""from std.collections import Index
for pos in [0, 1, 31, 32, 33, 63, 64]:
    var index: Index[Int, Int] = Index()
    for i in range(0, 65):
        if i != pos:
            assert index.insert(i, i)
    val original = index
    assert index.insert(pos, pos)
    assert original.length() == 64 and original.get(pos) == None
    assert index.length() == 65
    for i in range(0, 65):
        assert index.get(i) == Some(i)
""", "--list-elements", "64")
    # Both the source and key count exceed the single-list limit.
    check("""from std.collections import fold_by, FoldError
val groups = fold_by(range(0, 4096), x => 128 - (x % 129), 0, (n, x) => n + 1, max_groups = 129)
assert groups.map(g => g.length()) == Ok(129)
assert groups.map(g => g.get(128)) == Ok(Some(32))
assert groups.map(g => g.get(0)) == Ok(Some(31))
assert fold_by(range(0, 1000000), x => x, 0, (n, x) => n + 1, 2) == Err(FoldError.Limit(2, 2, 2))
""", "--list-elements", "64", "--list-work-bytes", "33554432")
    totals = {}
    for i in range(1024):
        k = (i * 73 + 19) % 257
        count, total = totals.get(k, (0, 0))
        totals[k] = (count + 1, total + i)
    check(f"""from std.collections import fold_by
val stats = fold_by(range(0, 1024), i => (i * 73 + 19) % 257, (0, 0), (s, i) => (s[0] + 1, s[1] + i))
assert stats.map(g => g.entries()) == Ok({sorted(totals.items())})
""")
    check((Path(__file__).parent / "fixtures/group_join.lsyn").read_text())
    # Cross multiple index page splits with two independent permutations.
    left_ids = [(i * 73 + 19) % 257 for i in range(257)]
    keys = [(i % 7, (i % 5, -i)) for i in left_ids]
    check(f"""from std.list import sorted
from std.collections import join_with
val keys = {keys}
val ordered = {sorted(keys)}
assert sorted(keys) == ordered
assert join_with(ordered, keys, a => a, b => b, (a, b) => b) == Ok(ordered)
""")
    children = [((i * 31 + 7) % 211, i) for i in range(733)]
    buckets = {k: [] for k in left_ids}
    for child in children:
        buckets[child[0]].append(child)
    check(f"""from std.collections import group_join
val parents = {left_ids}
val children = {children}
assert group_join(parents, children, x => x, row => row[0]) == Ok({list(buckets.items())})
""")
    # A growing group must not be copied on every append.
    check("""from std.collections import group_join
from std.list import collect
val ids = collect(range(0, 4096))
assert group_join([0], ids, x => x, y => 0) == Ok([(0, ids)])
""", "--list-work-bytes", "4194304")
    right_rows = [((i * 31 + 7) % 257, 3 * i + 1) for i in range(257)]
    lookup = dict(right_rows)
    check(f"""from std.collections import join_with
val left = {left_ids}
val right = {right_rows}
val rows = join_with(left, right, id => id, row => row[0], (id, row) => (id, row[1]))
assert rows == Ok({[(k, lookup[k]) for k in left_ids]})
""")
    check((Path(__file__).parent / "fixtures/zip_lists.lsyn").read_text())
    source.write_text("from std.list import zip_exact\nval rows = zip_exact([1], [2])\n")
    assert "E_MUST_USE" in run("check", source, status=1).stderr
    source.write_text("""from std.list import zip_with
function combine(a: Int, b: Int) -> Int:
    return Shared(a + b).get()
assert zip_with([1], [2], combine) == Ok([3])
""")
    assert "E_EFFECT" in run("check", source, status=1).stderr

    # Independent reference, including repeated elements and asymmetric pairs.
    left = [(i * 13 + 7) % 97 for i in range(257)]
    right = [(i * 17 + 3) % 83 for i in range(257)]
    check(f"""from std.list import zip_exact, zip_with
val left = {left}
val right = {right}
assert zip_exact(left, right) == Ok({list(zip(left, right))})
assert zip_with(left, right, (a, b) => 100 * a + b) == Ok({[100 * a + b for a, b in zip(left, right)]})
""")
    # Keep the amount of list work bounded even for a long pair of lists.
    check("""from std.list import zip_exact, zip_with, try_zip_with, collect
function safe(a: Int, b: Int) -> Result[Int, Bool]:
    return Ok(a + b)
val a = collect(range(0, 4096))
val b = collect(range(4096, 8192))
val sums = zip_with(a, b, (x, y) => x + y).value_or([])
assert sums.length() == 4096 and sums[4095] == 12286
assert try_zip_with(a, b, safe) == Ok(sums)
val pairs = zip_exact(a, b).value_or([])
assert pairs[4095] == (4095, 8191)
""", "--steps", "5000000", "--list-work-bytes", "8388608")

    # Exercise the entire CRC lookup table and nonzero continuation states.
    data = bytearray()
    for index in range(256):
        data.append((~zlib.crc32(data) ^ index) & 255)
    data.extend(reversed(range(256)))
    literal = "".join(f"\\x{b:02x}" for b in data)
    check(f'''from std.checksum import crc32, crc32_update
val data = b"{literal}"
assert crc32(b"") == 0
assert crc32(data) == {zlib.crc32(data)}
assert crc32_update(0x12345678, data) == {zlib.crc32(data, 0x12345678)}
assert crc32_update(0xffffffff, b"") == 0xffffffff
assert crc32_update(crc32(data[:257]), data[257:]) == crc32(data)
''')

    # Exercise multiple pages, repeated keys and a lazy source independently
    # of the ordering and counting algorithms in std.collections.
    data = [(i * 73 + 11) % 181 for i in range(512)]
    expected = Counter(data)
    checks = [
        "from std.collections import frequencies, frequencies_by, unique, unique_by",
        "from std import iter",
        "val empty: List[Int] = []",
        "assert frequencies(empty).length() == 0",
        "assert unique(empty) == empty",
        "val input = iter.map(range(0, 512), i => (i * 73 + 11) % 181)",
        "val counts = frequencies(input)",
        f"assert counts.length() == {len(expected)}",
        f"assert unique(input) == {list(dict.fromkeys(data))}",
        "val pairs = [(3, 10), (1, 20), (3, 30)]",
        "assert unique_by(pairs, x => x[0]) == [(3, 10), (1, 20)]",
        "assert frequencies_by(pairs, x => x[0]).get(3) == Some(2)",
        "assert pairs.length() == 3",
    ]
    checks += [f"assert counts.get({k}) == Some({n})" for k, n in expected.items()]
    check("\n".join(checks) + "\n")

    check("""from std.collections import group_by, group_by_bounded, GroupLimit
val empty: List[Int] = []
assert group_by(empty, x => x).length() == 0
assert group_by_bounded(empty, x => x, 0).map(g => g.length()) == Ok(0)
assert group_by_bounded([1], x => x, 0) == Err(GroupLimit(0))
val data = [(3, 10), (1, 20), (3, 30)]
val grouped = group_by(data, x => x[0])
assert grouped.entries() == [(1, [(1, 20)]), (3, [(3, 10), (3, 30)])]
assert group_by_bounded(data, x => x[0], 2).map(g => g.entries()) == Ok(grouped.entries())
assert group_by_bounded(range(0, 1000000), x => x, 2) == Err(GroupLimit(2))
val nested = [[2, 1], [1, 2], [2, 3]]
val by_first = group_by(nested, row => row[0])
assert by_first.get(2) == Some([[2, 1], [2, 3]])
assert by_first.get(3) == None
var snapshot = by_first.get(2).value_or([])
snapshot.append([2, 7])
assert by_first.get(2) == Some([[2, 1], [2, 3]])
""")

    groups = {}
    for value in data:
        groups.setdefault(value % 89, []).append(value)
    check(f"""from std.collections import group_by
from std import iter
val rows = iter.map(range(0, 512), i => (i * 73 + 11) % 181)
assert group_by(rows, x => x % 89).entries() == {sorted(groups.items())}
""")

    # Repeatedly copying both growing buckets would exhaust this budget.
    check("""from std.collections import group_by
val groups = group_by(range(0, 4096), x => x % 2)
val even = groups.get(0).value_or([])
assert even.length() == 2048
assert even[2047] == 4094
""", "--steps", "5000000", "--list-work-bytes", "2097152")

    # Neither the source nor the key directory must fit in one list.
    check("""from std.collections import group_by, group_by_bounded, GroupLimit
val groups = group_by(range(0, 64), x => x % 8)
assert groups.length() == 8
for k in range(0, 8):
    val bucket = groups.get(k).value_or([])
    assert bucket.length() == 8
    for i in range(0, 8):
        assert bucket[i] == 8 * i + k
val partial = group_by_bounded(range(0, 61), x => x % 8, 8)
assert partial.map(g => g.get(4)) == Ok(Some([4, 12, 20, 28, 36, 44, 52, 60]))
assert group_by_bounded(range(0, 1000), x => x // 8, 8) == Err(GroupLimit(8))
""", "--list-elements", "8")

    check("""from std.collections import group_by
val groups = group_by(range(0, 258), x => x % 129)
assert groups.length() == 129
for k in range(0, 129):
    assert groups.get(k) == Some([k, k + 129])
""", "--list-elements", "64")

    # Repeated keys must not copy the sorted index for every item.
    check("""from std.collections import group_by
val groups = group_by(range(0, 65536), x => x % 256)
assert groups.length() == 256
for k in range(0, 256):
    val bucket = groups.get(k).value_or([])
    assert bucket.length() == 256
    for i in range(0, 256):
        assert bucket[i] == 256 * i + k
""", "--list-elements", "256", "--list-work-bytes", "167772160")

    # Slot order differs from key order. Splits must not change existing
    # chains, and the directly assembled result must remain a writable Index.
    check("""from std.collections import group_by, group_by_bounded, GroupLimit
val input = range(0, 579)
var groups = group_by(input, i => 192 - i % 193)
val limited = group_by_bounded(input, i => 192 - i % 193, 193)
assert limited.map(g => g.entries()) == Ok(groups.entries())
assert group_by_bounded(input, i => 192 - i % 193, 192) == Err(GroupLimit(192))
val snapshot = groups
for k in range(0, 193):
    assert groups.get(k) == Some([192 - k, 385 - k, 578 - k])
assert groups.remove(128) == Some([64, 257, 450])
assert groups.put(63, [7]) == Some([129, 322, 515])
assert groups.insert(193, [8])
assert groups.length() == 193
assert groups.get(128) == None
assert groups.get(63) == Some([7])
assert snapshot.get(128) == Some([64, 257, 450])
assert snapshot.get(63) == Some([129, 322, 515])
assert snapshot.get(193) == None
""")

    # The per-list limit still applies to every individual result bucket.
    source.write_text("""from std.collections import group_by
val groups = group_by(range(0, 9), x => x % 2)
assert groups.length() == 2
""")
    for mode in ("start", "start-jit"):
        error = run(mode, "--list-elements", "4", source, status=1)
        assert "E_LIMIT" in error.stderr and "List exceeds element budget" in error.stderr
    run("build", "-O2", "--list-elements", "4", source, app)
    error = subprocess.run([app], cwd=work, capture_output=True, text=True, timeout=20)
    assert error.returncode == 1 and "List exceeds element budget" in error.stderr
