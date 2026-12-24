"""Edit dependencies while the same REPL process retains user values."""
from pathlib import Path
import subprocess
import sys
import tempfile


def session(root, jit):
    model = root / "pkg" / "model.lang"
    model.parent.mkdir()
    api = root / "api.lang"
    original = """module pkg.model
public struct Item[T]:
    value: T

public struct Card:
    label: Text
    module backing: Text

public function card() -> Card:
    return Card("visible", "hidden")

## First version
public function score(x: Item[Int]) -> Int:
    return x.value + 1
"""
    model.write_text(original)
    api.write_text("""module api
from pkg.model import Item, score
public function read(x: Item[Int]) -> Int:
    return score(x)
""")
    empty = root / "empty.lang"
    empty.write_text("")
    (root / "script.lang").write_text('ignore console.write_line("unexpected")\n')
    (root / "extra.lang").write_text("module extra\nfrom pkg.model import Item\n")
    args = [sys.argv[1], "repl", *jit]
    if jit:
        args += ["--root", str(root)]
    proc = subprocess.Popen(args, cwd=root.parent if jit else root,
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)

    def send(code, *expected):
        proc.stdin.write(code + "\n")
        proc.stdin.flush()
        for line in expected:
            got = proc.stdout.readline()
            if got != line + "\n":
                raise AssertionError((code, line, got))

    try:
        send("import empty\nimport api\nfrom pkg.model import Item, score\n"
             "val items = [Item(12)]\nval token = Shared(1)\nval alias = token\n"
             "val other = {1: 2}\napi.read(items[0])", "13")
        send(":modules", "api", "empty", "pkg.model", "std.collections")
        send("function current() -> Int:\n    return api.read(Item(12))\n\ncurrent()", "13")
        send('from pkg.model import card\n{"x": card()}', '{"x": pkg::model::Card(label = "visible", ...)}')
        send(":help score", "function score(x: Item[Int]) -> Int:", "First version")
        # Saved function values keep their original code, including transitive calls.
        send("val previous: (Item[Int]) -> Int effects [] = x => api.read(x)")
        updated = original.replace("First", "Second").replace("+ 1", "+ 2")
        model.write_text(updated)
        empty.write_text("invalid !\n")
        send("import extra\nfrom std import list\napi.read(items[0])", "13")
        send(":help score", "function score(x: Item[Int]) -> Int:", "First version")
        empty.write_text("")
        send(":reload\napi.read(items[0])\ncurrent()\nalias == token\nother", "14", "14", "true", "{1: 2}")
        send(":help score", "function score(x: Item[Int]) -> Int:", "Second version")
        send("previous(items[0])\ncurrent()", "13", "14")
        model.write_text(original.replace("value: T", "value: T\n    other: Int = 0"))
        send(":reload\napi.read(items[0])", "14")
        model.write_text(original.replace("x.value + 1", "unknown_variable"))
        send(":reload\ncurrent()", "14")
        model.unlink()
        send("from std import numbers\n:reload\ncurrent()", "14")
        send(":help score", "function score(x: Item[Int]) -> Int:", "Second version")
        model.write_text(original.replace("+ 1", "+ 5"))
        send(":reload\ncurrent()", "17")
        send("import script\ncurrent()", "17")
        # A failed cell must not pin the sources of a newly imported module.
        fresh = root / "fresh.lang"
        fresh.write_text("public function read() -> Int:\n    return 3\n")
        send(':reset\nfrom fresh import (\n    read,\n)\nassert false, "rollback"\n\n42', "42")
        fresh.write_text("public function read() -> Int:\n    return 9\n")
        send("from fresh import read\nread()", "9")
        # Empty lists must participate in compatibility checks.
        send("from pkg.model import Item\nval vacant: List[Item[Int]] = []\nvacant.length()", "0")
        model.write_text(original.replace("value: T", "value: T\n    other: Int = 0"))
        send(":reload\nvacant.length()", "0")
        send(":quit")
        out, err = proc.communicate(timeout=10)
        if proc.returncode != 1 or out or err.count("error[") != 6:
            raise AssertionError((proc.returncode, out, err))
        for text in ("E_REPL_RELOAD", "binding 'items'", "binding 'vacant'", "unknown_variable",
                     "model.lang:", "E_IMPORT", "E_MODULE", "E_ASSERT", "rollback"):
            if text not in err:
                raise AssertionError((text, err))
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


for options in ([], ["--jit"]):
    with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
        session(Path(work), options)

# No-op reloads keep the last machine code. A changed function must
# invalidate that code even when the exact same command follows.
with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
    root = Path(work)
    mod = root / "calc.lang"
    mod.write_text("public function read() -> Int:\n    return 3\n")
    args = [sys.argv[1], "repl", "--root", str(root), "--jit"]
    with subprocess.Popen(args, cwd=root.parent, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as proc:
        proc.stdin.write("import calc\ncalc.read()\n:reload\ncalc.read()\n:stats\n")
        proc.stdin.flush()
        assert proc.stdout.readline() == "3\n"
        assert proc.stdout.readline() == "3\n"
        assert " hits=1 " in proc.stdout.readline()
        mod.write_text("public function read() -> Int:\n    return 8\n")
        out, err = proc.communicate(":reload\ncalc.read()\n:stats\n:quit\n", timeout=10)
        if proc.returncode or err or not out.startswith("8\n") or " hits=1 " not in out:
            raise AssertionError((out, err))
    invalid = subprocess.run([sys.argv[1], "repl", "--root", str(mod)],
                             input="", capture_output=True, text=True, timeout=10)
    if invalid.returncode != 1 or "E_IMPORT" not in invalid.stderr:
        raise AssertionError(invalid)

# Distinct implementations occupy the same byte offsets. Each frame must
# report the version that ran, even through a saved function after reload.
for options in ([], ["--jit"]):
    with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
        source = Path(work) / "calc.lang"
        source.write_text("public function div(x: Int) -> Int:\n    return 17 // x\n")
        args = [sys.argv[1], "repl", "--trace", "--root", work, *options]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True) as proc:
            proc.stdin.write("import calc\nval old: (Int) -> Int effects [] = x => calc.div(x)\nold(1)\n")
            proc.stdin.flush()
            assert proc.stdout.readline() == "17\n"
            source.write_text("public function div(x: Int) -> Int:\n    return 99 // x\n")
            out, err = proc.communicate(":reload\nold(0)\ncalc.div(0)\n", timeout=10)
            parts = err.split("error[E_DIVIDE_ZERO]")
            if (proc.returncode != 1 or out or len(parts) != 3 or parts[0]
                    or "calc.lang [<repl:2>]:2:15" not in parts[1]
                    or "return 17 // x" not in parts[1] or "return 99 // x" in parts[1]
                    or "called from: <repl:5>:1:1" not in parts[1]
                    or "calc.lang:2:15" not in parts[2] or "return 99 // x" not in parts[2]):
                raise AssertionError((out, err))

# More than 16 MiB of distinct assignments over time must fit when only the
# last definition is live. Check the original source after repeated slot reuse.
with tempfile.TemporaryFile(mode="w+") as commands:
    commands.write("var f: (Int) -> Int effects [] = x => x\n")
    for i in range(300):
        commands.write(f"f = x => {i} // x # " + "a" * 60000 + "\n")
    commands.write(":stats\nf(1)\nf(0)\n:reset\n:stats\n")
    commands.seek(0)
    proc = subprocess.run([sys.argv[1], "repl"], stdin=commands, capture_output=True,
                          text=True, timeout=15)
    assert proc.returncode == 1 and proc.stderr.count("error[") == 1
    assert "E_DIVIDE_ZERO" in proc.stderr and "<repl:301>:1:14" in proc.stderr
    assert "f = x => 299 // x" in proc.stderr
    assert "callable_modules=1\n299\n" in proc.stdout and proc.stdout.count("callable_modules=") == 1
