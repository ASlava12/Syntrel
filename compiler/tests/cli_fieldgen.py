"""Generate named field parsers and check their behavior across backends."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
standards = Path(__file__).resolve().parents[2] / "examples/protocol/standards"


def verify(src, expected, *args):
    app = work / src.stem
    subprocess.run([cli, "build", "-O2", src, app], check=True)
    for cmd in [[cli, "start", src], [cli, "start-jit", src], [app]]:
        assert subprocess.check_output([*cmd, *args]) == expected, cmd


with tempfile.TemporaryDirectory() as temp:
    work = Path(temp)
    verify(standards / "rtsp_profile.lsyn", (standards / "rtsp_fields.lsyn").read_bytes())
    verify(standards / "rtsp_check.lsyn",
           b"OPTIONS * RTSP/2.0\r\nCSeq: 1\r\n\r\n"
           b"OPTIONS rtsps://[::1]:322/a%2Fb?q RTSP/2.0\r\nUser-Agent: Test/1.0 \r\n"
           b"X-Note: a:b\r\ncSeQ:\t999999999 \r\n\r\n")

    driver = work / "driver.lsyn"
    driver.write_text(r'''from std.fieldgen import generate, Field, Rule
assert generate([Field("X", Rule.Allow), Field("x", Rule.Reject)]).is_err()
for bad in ["", "A B", "a\n", "a:b", "a\"b", "é", "a_b"]:
    assert generate([Field(bad, Rule.Allow)]).is_err()
    assert generate([Field("x", Rule.HasToken(bad))]).is_err()
val rules = [Field("2-Id", Rule.Capture), Field("Type", Rule.Optional),
             Field("Accept", Rule.HasToken("yes")), Field("Must", Rule.RequiredOnce),
             Field("Once", Rule.Unique), Field("Extra", Rule.Allow), Field("Bad", Rule.Reject)]
console.write_line(generate(rules, reject_unknown = true).value_or(""))?
''')
    for module, body in [("typed", subprocess.check_output([cli, "start", driver])),
                         ("open_block", None), ("closed_block", None)]:
        if body is None:
            flag = "true" if module == "closed_block" else "false"
            src = work / "empty.lsyn"
            src.write_text("from std.fieldgen import generate\n"
                           f'console.write_line(generate([], reject_unknown = {flag}).value_or(""))?\n')
            body = subprocess.check_output([cli, "start", src])
        (work / (module + ".lsyn")).write_bytes(f"module {module}\nfrom std import fields\n".encode() + body)
    check = work / "check.lsyn"
    check.write_text(r'''import typed
import open_block
import closed_block
from std import fields
val message = b"2-Id: a\r\nMust:"
val n = message.byte_length()
assert typed.parse_fields(b"x" + message + b"suffix", 1, n + 1) == Some(typed.Fields(fields.Span(6, 8), None, false))
assert typed.parse_fields(message, 1, 0).is_none()
assert typed.parse_fields(message, 0, n + 1).is_none()
assert typed.parse_fields(b"2-Id: a", 0, 7).is_none()
val good = message + b"\r\nType:b\r\nAccept: no\r\nAccept: yEs , no\r\nExtra:1\r\nExtra:2"
assert typed.parse_fields(good, 0, good.byte_length()) == Some(typed.Fields(fields.Span(5, 7), Some(fields.Span(n + 7, n + 8)), true))
for extra in [b"Other: 2", b"Bad: 1", b"Must: 1", b"Once: 1\r\noNCe: 2", b"2-Id: b", b"Type:b\r\nType:a", b""]:
    val raw = message + b"\r\n" + extra
    assert typed.parse_fields(raw, 0, raw.byte_length()).is_none()
assert open_block.parse_fields(message, 0, n).is_some()
assert open_block.parse_fields(b"x: \n", 0, 4).is_none()
assert closed_block.parse_fields(message, 0, n).is_none()
assert closed_block.parse_fields(b"", 0, 0).is_some()
console.write_line("ok")?
''')
    verify(check, b"ok\n")
