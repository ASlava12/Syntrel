"""Inject one redundant copy in Edge and KV without changing program output."""
import hashlib
import itertools
import runpy
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
compiler = Path(__file__).resolve().parents[1]
tool = compiler / "compare-data-cost.py"


def run(*args, code=0):
    p = subprocess.run([sys.executable, tool, *args], capture_output=True, text=True)
    assert p.returncode == code, (args, p.stdout, p.stderr)
    return p.stdout + p.stderr


def layouts():
    for length in range(5):
        for order in itertools.permutations(range(4), length):
            yield {value: ("src", line, 17, "concat", "output")
                   for line, value in enumerate(order, 1)}


# Exhaust insertions, deletions and permutations of up to four unique
# expressions. No endpoint may disappear or be charged twice.
align = runpy.run_path(str(tool))["align"]
for old, new in itertools.product(layouts(), repeat=2):
    left, right = dict.fromkeys(old.values()), dict.fromkeys(new.values())
    pairs = list(align(left, right, old, new))
    assert sorted(x for x, y in pairs if x) == sorted(left)
    assert sorted(y for x, y in pairs if y) == sorted(right)
    assert all((old[k], new[k]) in pairs for k in old.keys() & new.keys())
    assert set(align(right, left, new, old)) == {(y, x) for x, y in pairs}


cases = {
    "edge": r'''from http1 import parse, Request
val raw = "GET /hello HTTP/1.1\r\nHost: A.Test\r\nConnection: close"
val input = raw
assert parse(input) == Some(Request("GET", "a.test", "/hello", true))
console.write_line(input)?
''',
    "kv": '''from journal import empty, encode_entry
val raw = "hello"
val input = raw
val entry = encode_entry(1, "key", Some(input)).value_or(b"")
var store = empty()
assert store.replay(entry[:entry.byte_length() - 1])
assert store.get("key") == Some(raw)
console.write_line(input)?
''',
}
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    for name, program in cases.items():
        src = root / name
        src.mkdir()
        for module in (compiler.parent / "examples" / name / "src").glob("*.lsyn"):
            if module.name != "main.lsyn":
                shutil.copy(module, src)
        main = src / "main.lsyn"
        record = ("record", main, "--compiler", cli, "--workload", name)
        first, second = src / "a.json", src / "b.json"
        jit_first, jit_second = src / "jit-a.json", src / "jit-b.json"
        main.write_text(program)
        run(*record, jit_first, "--engine", "jit")
        run(*record, first)
        main.write_text(program.replace("input = raw", 'input = raw[:1] + raw[1:]'))
        run(*record, second)
        run(*record, jit_second, "--engine", "jit")
        assert "incompatible profiles: mode" in run("diff", first, jit_first, code=2)
        for aot, jit in ((first, jit_first), (second, jit_second)):
            left, right = json.loads(aot.read_text()), json.loads(jit.read_text())
            for key in ("stdin", "stdout", "list_work", "peak_list", "peak_int", "peak_blob", "sites"):
                assert left[key] == right[key], (name, key, left[key], right[key])
        jit_diff = run("diff", jit_first, jit_second, "--fail-on-copy", code=1)
        message = run("diff", first, second, "--fail-on-copy", code=1)
        assert "includes compilation and reporting" in jit_diff
        assert [s for s in jit_diff.splitlines() if not s.startswith("process_ns")] == [
            s for s in message.splitlines() if not s.startswith("process_ns")]
        print(name, message)
        assert "main.lsyn:3:" in message and "Text concat" in message
        assert ("(+104)" if name == "edge" else "(+10)") in next(
            line for line in message.splitlines() if line.startswith("payload_copied:"))
        assert ("payload_copied +52" if name == "edge" else "payload_copied +5") in next(
            line for line in message.splitlines() if "Text concat" in line)
        # Insert a comment before all entry sites. The library paths stay fixed.
        main.write_text("# shifted\n" + main.read_text())
        for engine, previous in (("jit", jit_second), ("aot", second)):
            shifted = src / f"{engine}-shifted.json"
            run(*record, shifted, "--engine", engine)
            assert "main.lsyn" not in run("diff", previous, shifted, "--fail-on-copy")
        run("diff", second, first, "--fail-on-copy")
        assert "main.lsyn" not in run("diff", first, first, "--fail-on-copy")

    bad = root / "bad.json"
    baseline = json.loads(first.read_text())
    for key in ("workload", "stdin", "stdout", "target", "mode"):
        bad.write_text(json.dumps({**baseline, key: "different"}))
        assert "incompatible profiles: " + key in run("diff", first, bad, code=2)
    bad.write_text(json.dumps({**baseline, "sites": baseline["sites"][:-1]}))
    assert "incomplete" in run("diff", first, bad, code=2)
    main.write_text('var text = "a"\n' + 'text = text + "b"\n' * 12 + 'console.write_line(text)?\n')
    many = root / "many.json"
    run(*record, many)
    assert json.loads(many.read_text())["count"] >= 12
    assert all("source_line" not in row for row in json.loads(many.read_text())["sites"]
               if row["operation"] == "Text concat")
    jit_many = root / "jit-many.json"
    run(*record, jit_many, "--engine", "jit", "--level", "O0", "--optimize-data")
    assert json.loads(jit_many.read_text())["count"] >= 12
    assert "jit -O0 --data-cost --optimize-data" == json.loads(jit_many.read_text())["mode"]
    assert "incompatible profiles: stdout" in run("diff", first, many, code=2)
    changed = root / "changed.json"
    main.write_text(main.read_text().replace('text + "b"', '(text + "") + "b"', 1))
    run(*record, changed)
    assert "main.lsyn:2:" in run("diff", many, changed)
    # Same column and operation on both lines. Reserve both ends of a
    # swap before falling back to coordinates, even if the source is gone.
    a = 'val first = raw + "A"\n'
    b = 'val other = raw + "BBBBB"\n'
    c = 'val extra = raw + "X"\n'
    checks = 'assert first.byte_length() > 0\nassert other.byte_length() > 0\n'

    def sample(label, lines, raw="я"):
        main.write_text(f'val raw = "{raw}"\n' + lines + checks, encoding="utf-8")
        output = root / (label + ".json")
        run(*record, output, "--engine", "jit")
        return output

    original = sample("original", a + b)
    swapped = sample("swapped", b + a)
    grown = sample("grown", b + a, "яя")
    inserted = sample("inserted", c + a + b + "assert extra.byte_length() > 0\n")
    main.unlink()
    assert "main.lsyn" not in run("diff", original, swapped, "--fail-on-copy")
    for left, right, delta, code in ((original, grown, "+2", 1), (grown, original, "-2", 0)):
        result = run("diff", left, right, "--fail-on-copy", code=code)
        assert "main.lsyn:2:17 (was 3:17)" in result and "main.lsyn:3:17 (was 2:17)" in result
        assert result.count("payload_copied " + delta) == 2
    for left, right, delta, code in ((original, inserted, "+3", 1), (inserted, original, "-3", 0)):
        result = run("diff", left, right, "--fail-on-copy", code=code)
        assert result.count("main.lsyn") == 1 and "main.lsyn:2:17" in result
        assert "payload_copied " + delta in result
    legacy = json.loads(original.read_text())
    for site in legacy["sites"]:
        site.pop("source_line", None)
    bad.write_text(json.dumps(legacy))
    assert "main.lsyn" not in run("diff", bad, original)
    assert "(was " not in run("diff", bad, swapped)
    legacy["sites"][0]["source_line"] = "not-a-digest"
    bad.write_text(json.dumps(legacy))
    assert "invalid source line fingerprint" in run("diff", bad, original, code=2)
    main.write_text(program)
    fixture = root / "input.txt"
    for value in ("one", "two"):
        fixture.write_text(value)
        run(*record, root / value, "--fixture", fixture)
    assert "incompatible profiles: fixtures" in run("diff", root / "one", root / "two", code=2)
    source = compiler.parent / "docs/tutorial/examples/error_lines.lsyn"
    item = root / "input.log"
    rows = []
    for value in ("ok\nERROR x\n", "a\nERROR x\n"):
        item.write_bytes(value.encode())
        profile = root / f"stdin-{len(rows)}.json"
        run("record", source, profile, "--compiler", cli, "--engine", "jit",
            "--workload", "lines", "--input", item)
        assert json.loads(profile.read_text())["stdout"] == hashlib.sha256(b"2: ERROR x\n").hexdigest()
        rows.append(profile)
    assert "incompatible profiles: stdin" in run("diff", *rows, code=2)
    main.write_text("assert false\n")
    failed = root / "failed.json"
    for engine in ("jit", "aot"):
        failure = run(*record, failed, "--engine", engine, code=2)
        assert "E_ASSERT" in failure and "main.lsyn:1:1" in failure
        assert "sites-v1" not in failure and not failed.exists()
