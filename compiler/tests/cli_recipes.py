"""Task lookup, standalone examples and collection algorithms across backends."""
from collections import Counter
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
recipes = Path(__file__).resolve().parents[2] / "examples/recipes"


def run(*args, status=0):
    p = subprocess.run([cli, *args], cwd=work, capture_output=True, text=True, timeout=30)
    assert p.returncode == status, (args, p)
    return p


def check(code):
    source.write_text(code)
    run("start", source)
    run("start-jit", source)
    run("build", "-O2", source, app)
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
                       ("бинарный поиск", "std.list.binary_search"),
                       ("resolve relative link", "std.uri.resolve")]:
        result = run("find", "--tsv", term).stdout
        assert result == run("find", "--tsv", *term.split()).stdout
        assert name in result and " [example]" in result
        assert run("find", "--example", term).stdout == bodies[name]
    assert run("find", "--example", "unique").stdout == bodies["std.collections.unique"]
    for term in ("remove duplicates", "xyz_missing", "coap"):
        p = run("find", "--example", term, status=1)
        assert not p.stdout and "E_ARGUMENT" in p.stderr
    for args in [("--tsv", "  "), ("--example",), ("--example", "--tsv")]:
        assert not run("find", *args, status=2).stdout
    assert source.read_text() == "invalid project content\n"

    for body in bodies.values():
        check(body)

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
