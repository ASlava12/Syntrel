"""Offline catalog, imports and noncopyable resources in a directory with no project."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
repo = Path(__file__).resolve().parents[2]


def run(*args, status=0):
    p = subprocess.run([cli, *args], cwd=work, capture_output=True, text=True, timeout=15)
    assert p.returncode == status, (args, p)
    return p


with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "main.lsyn"
    source.write_text("invalid project content\n")
    assert "find" in run("--help").stdout and "--tsv" in run("--help", "find").stdout
    for args in [(), ("--wrong",), ("",)]:
        run("find", *args, status=2)
    assert not run("find", "zzz_not_an_export").stdout
    assert not run("find", "coap", "блочная").stdout
    assert not run("find", "std.net.exchange").stdout
    assert "Outside scope" in run("find", "CoAP", "8323").stdout
    rows = [line.split("\t") for line in run("find", "--tsv").stdout.splitlines()]
    assert all(len(row) == 5 for row in rows)
    assert len({row[1] for row in rows}) == len(rows)
    imports = {}
    profiles = []
    methods = {}
    core = {}
    for kind, name, use, declaration, note in rows:
        if kind == "profile":
            assert note and declaration and (repo / use).is_file()
            profiles.append(name)
            continue
        if kind == "core":
            assert not use and name.startswith(("core.Option.", "core.Result."))
            core[name] = declaration
            continue
        if kind in ("method", "associated"):
            module, owner, member = name.rsplit(".", 2)
            assert use in imports[module] and use == f"from {module} import {owner}"
            assert declaration.startswith(owner) and f"function {member}" in declaration
            assert ("self: Self" in declaration) == (kind == "method")
            methods.setdefault(module, []).append(member)
            continue
        assert kind == "std"
        module, symbol = name.rsplit(".", 1)
        assert use == f"from {module} import {symbol}"
        imports.setdefault(module, []).append(use)
    assert len(profiles) == len(re.findall(r"^\| \[", (repo / "examples/protocol/standards/README.md").read_text(), re.M))
    modules = {f"std.{p.stem}": p for p in (repo / "stdlib/std").glob("*.lsyn")}
    assert imports.keys() == modules.keys()
    for module, lines in imports.items():
        symbols = re.findall(r"^public (?:function|struct|enum|const|interface) (\w+)", modules[module].read_text(), re.M)
        assert lines == [f"from {module} import {s}" for s in symbols]
        members = re.findall(r"^    (?:public )?function (\w+)", modules[module].read_text(), re.M)
        assert members == methods.get(module, []), module
        source.write_text("\n".join(lines) + "\n")
        run("check", source)

    for owner in ("Option", "Result"):
        path = repo / f"stdlib/core/{owner.lower()}.lsyn"
        names = re.findall(r"^    function (\w+)", path.read_text(), re.M)
        assert {k for k in core if k.startswith(f"core.{owner}.")} == {f"core.{owner}.{n}" for n in names}

    def lookup(*terms):
        records = run("find", "--tsv", *terms).stdout.splitlines()
        assert len(records) == 1, records
        return records[0].split("\t")

    output = lookup("std.writer.ByteOutput.write_bytes")
    assert output[0] == "method" and output[2] == "from std.writer import ByteOutput"
    assert "Result[Unit, E]" in output[3]
    assert lookup("std.json.ArrayWriter.write")[0] == "method"

    contract = lookup("std.reader.RecordDecoder.push_at")
    assert contract[0] == "method" and contract[2] == "from std.reader import RecordDecoder"
    assert contract[3].startswith("RecordDecoder[T, E]  function push_at(")
    assert "Result[Option[(T, UInt[64])], E]" in contract[3]

    # Use the result verbatim, without a manifest or resource settings.
    row = lookup("STD.BYTES", "BASE64_DECODE")
    source.write_text(row[2] + '\nassert base64_decode(b"YQ==") == Some(b"a")\n')
    for command in ("start", "start-jit"):
        run(command, source)
    app = Path(work) / "app"
    run("build", source, app)
    subprocess.run([app], cwd=work, check=True, timeout=10)
    row = lookup("std.net.Server", "@resource")
    assert row[3].startswith("@resource ")
    source.write_text(row[2] + "\nfunction duplicate(borrow server: Server) -> Server:\n    return server\n")
    for args in [("check",), ("start",), ("start-jit",), ("build",)]:
        extra = [app] if args == ("build",) else []
        assert "E_COPY" in run(*args, source, *extra, status=1).stderr

    put = lookup("Map.put")
    assert put[1] == "std.collections.Map.put" and "inout self:" in put[3]
    assert "previous value" in put[4] and "Map[K, V]" in put[3]
    assert "borrow self:" in lookup("Map.get")[3]
    assert "effects []" in lookup("std.json.Document.text")[3]
    assert lookup("core.Option.transpose")[3].startswith("Option[Result[T, E]]")
    factory = lookup("Set.from_values")
    assert factory[0] == "associated"
    split = lookup("std.bytes.Split.next")
    close = lookup("std.net.Server.close")
    assert "take self:" in close[3]
    program = [r[2] for r in (put, factory, split, close)]
    source.write_text("\n".join(program) + """
from std.bytes import split

function release(take server: Server):
    Server.close(take server)

var counts: Map[Text, Int] = Map()
assert counts.put("x", 1) == None
assert counts.put("x", 2) == Some(1)
assert counts.get("x").map(n => n + 1) == Some(3)
assert Set::[Int].from_values([1, 2, 1]).length() == 2
assert split(b"abc", b",").next().is_some()
val value: Option[Result[Int, Text]] = Some(Ok(5))
assert value.transpose() == Ok(Some(5))
""")
    for command in ("start", "start-jit"):
        run(command, source)
    run("build", source, app)
    subprocess.run([app], cwd=work, check=True, timeout=10)
    source.write_text(close[2] + """
function bad(take server: Server):
    Server.close(take server)
    ignore server.port()
""")
    for args in [("check", source), ("start", source), ("start-jit", source), ("build", source, app)]:
        assert "E_MOVE" in run(*args, status=1).stderr
