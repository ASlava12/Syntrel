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
    for kind, name, use, declaration, note in rows:
        if kind == "profile":
            assert note and declaration and (repo / use).is_file()
            profiles.append(name)
            continue
        assert kind == "std"
        module, symbol = name.rsplit(".", 1)
        assert use == f"from {module} import {symbol}"
        imports.setdefault(module, []).append(use)
    assert len(profiles) == len(re.findall(r"^\| \[", (repo / "examples/protocol/standards/README.md").read_text(), re.M))
    modules = {f"std.{p.stem}": p for p in (repo / "stdlib/std").glob("*.lsyn")}
    assert imports.keys() == modules.keys()
    for module, lines in imports.items():
        symbols = re.findall(r"^public (?:function|struct|enum|const) (\w+)", modules[module].read_text(), re.M)
        assert lines == [f"from {module} import {s}" for s in symbols]
        source.write_text("\n".join(lines) + "\n")
        run("check", source)

    def lookup(*terms):
        records = run("find", "--tsv", *terms).stdout.splitlines()
        assert len(records) == 1, records
        return records[0].split("\t")

    # Use the result verbatim, without a manifest or resource settings.
    row = lookup("STD.BYTES", "BASE64_DECODE")
    source.write_text(row[2] + '\nassert base64_decode(b"YQ==") == Some(b"a")\n')
    for command in ("start", "start-jit"):
        run(command, source)
    app = Path(work) / "app"
    run("build", source, app)
    subprocess.run([app], cwd=work, check=True, timeout=10)
    row = lookup("std.net.Server")
    assert row[3].startswith("@resource ")
    source.write_text(row[2] + "\nfunction duplicate(borrow server: Server) -> Server:\n    return server\n")
    for args in [("check",), ("start",), ("start-jit",), ("build",)]:
        extra = [app] if args == ("build",) else []
        assert "E_COPY" in run(*args, source, *extra, status=1).stderr
