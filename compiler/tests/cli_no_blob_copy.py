"""Conservative MIR checks for native Text/Bytes payload copies."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
edge = Path(__file__).resolve().parents[2] / "examples/edge/src/http1_request.lsyn"


def run(*args, error=None):
    p = subprocess.run([cli, "check", *args], capture_output=True, text=True)
    if error:
        assert p.returncode and error in p.stderr, (args, p.stdout, p.stderr)
    else:
        assert not p.returncode, (args, p.stdout, p.stderr)
    return p.stdout + p.stderr


flag = "--no-blob-copy"
assert "http1_request::parse_line" in run(flag, "parse_line", edge)
failure = run(flag, "parse_head", edge, error="E_BLOB_COPY")
assert "decoding a byte range" in failure and "parse_preconditions" in failure and "called from http1_request::parse_head" in failure
run(flag, "missing", edge, error="E_FUNCTION")
run(flag, error="E_ARGUMENT")
run(flag, "parse_line", flag, "parse_line", edge, error="E_ARGUMENT")
run("--session", flag, "parse_line", edge, error="E_ARGUMENT")

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "main.lsyn"
    path.write_text("""function read(borrow raw: Bytes, offset: UInt[64]) -> UInt[8]:
    return raw[offset]

function inspect(borrow raw: Bytes, at: UInt[64]) -> UInt[8]:
    return read(raw, at)

function unrelated(raw: Text) -> Text:
    return raw + "!"
""")
    assert "functions checked: 2" in run("--data-cost", flag, "inspect", path)
    assert "concatenation" in run(flag, "unrelated", path, error="E_BLOB_COPY")
    assert "E_BLOB_COPY" not in run(path)
    path.write_text(path.read_text().replace("raw[offset]", "raw[offset:][0]") + """
function entry(borrow raw: Bytes) -> UInt[8]:
    return inspect(raw, 0)
""")
    failure = run(flag, "entry", path, error="E_BLOB_COPY")
    assert "slice" in failure and "main.lsyn:2:" in failure, failure
    assert "called from inspect" in failure and "called from entry" in failure, failure
    assert "main.lsyn:5:" in failure and "main.lsyn:11:" in failure, failure

    path.write_text("""function walk(raw: Bytes, n: UInt[64]) -> Bytes:
    if n > 0:
        return walk(raw, n - 1)
    return raw
""")
    assert "No derived" in run(flag, "walk", path)
    path.write_text(path.read_text().replace("return raw", 'return raw + b"!"'))
    assert "concatenation" in run(flag, "walk", path, error="E_BLOB_COPY")
    path.write_text("""function left(raw: Bytes, n: UInt[64]) -> Bytes:
    if n > 0:
        return right(raw, n - 1)
    return raw

function right(raw: Bytes, n: UInt[64]) -> Bytes:
    if n > 0:
        return left(raw, n - 1)
    return raw
""")
    assert "functions checked: 2" in run(flag, "left", path)
    path.write_text(path.read_text().rstrip() + ' + b"!"\n')
    failure = run(flag, "left", path, error="E_BLOB_COPY")
    assert "in right" in failure and "called from left" in failure
    path.write_text("""function apply(raw: Text, f: (Text) -> Text effects []) -> Text:
    return f(raw)
""")
    assert "indirect call" in run(flag, "apply", path, error="E_BLOB_COPY")

    # The bound covers native payloads. List slot copies are a separate cost.
    path.write_text("""function second(borrow data: List[Bytes]) -> Bytes:
    match data:
        case [_, *rest]:
            return rest[0]
        case _:
            return b""

function encode(borrow text: Text) -> Bytes:
    return text.encode_utf8()

function tail(borrow data: List[Bytes]) -> List[Bytes]:
    return data[1:]
""")
    for name in ("second", "encode", "tail"):
        assert "No derived" in run(flag, name, path)
    path.write_text("""function tail(borrow data: List[Bytes]) -> List[Bytes]:
    match data:
        case [_, *rest]:
            return rest
        case _:
            return []
""")
    failure = run(flag, "tail", path, error="E_ACCESS")
    assert "rest bound here" in failure and "No derived" not in failure

    # Keep the generated protocol untouched. Compare two callers that parse
    # the same request, one after rebuilding the input from two slices.
    for source in (edge, edge.with_name("http1_syntax.lsyn")):
        shutil.copy(source, tmp)
    clean = r'''from http1_request import parse_line

function inspect(borrow raw: Bytes) -> Bool:
    return parse_line(raw, 0, raw.byte_length()).is_some()

assert inspect(b"GET /demo HTTP/1.1\r\n")
'''

    def profile():
        return subprocess.run([cli, "start-jit", "--data-cost", path],
                              check=True, capture_output=True, text=True).stderr

    path.write_text(clean)
    assert "No derived" in run(flag, "inspect", path)
    assert "measured Text/Bytes" not in profile()
    path.write_text(clean.replace("parse_line(raw,", "parse_line(raw[0:3] + raw[3:],"))
    failure = run(flag, "inspect", path, error="E_BLOB_COPY")
    assert "main.lsyn:4:26" in failure and "slice" in failure
    assert "copied 40 bytes" in profile()
