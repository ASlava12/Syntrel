"""Inject one redundant copy in Edge and KV without changing program output."""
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
        main.write_text(program)
        run(*record, first)
        main.write_text(program.replace("input = raw", 'input = raw[:1] + raw[1:]'))
        run(*record, second)
        message = run("diff", first, second, "--fail-on-copy", code=1)
        print(name, message)
        assert "main.lsyn:3:" in message and "Text concat" in message
        assert ("(+104)" if name == "edge" else "(+10)") in next(
            line for line in message.splitlines() if line.startswith("payload_copied:"))
        assert ("payload_copied +52" if name == "edge" else "payload_copied +5") in next(
            line for line in message.splitlines() if "Text concat" in line)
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
    assert "incompatible profiles: stdout" in run("diff", first, many, code=2)
    changed = root / "changed.json"
    main.write_text(main.read_text().replace('text + "b"', '(text + "") + "b"', 1))
    run(*record, changed)
    assert "main.lsyn:2:" in run("diff", many, changed)
    fixture = root / "input.txt"
    for value in ("one", "two"):
        fixture.write_text(value)
        run(*record, root / value, "--fixture", fixture)
    assert "incompatible profiles: fixtures" in run("diff", root / "one", root / "two", code=2)
    main.write_text("assert false\n")
    failed = root / "failed.json"
    run(*record, failed, code=2)
    assert not failed.exists()
