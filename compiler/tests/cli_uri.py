"""HTTP origin form and component encoding in all three execution modes."""
from pathlib import Path
import subprocess
import sys
import tempfile
from urllib.parse import quote_from_bytes

cli = Path(sys.argv[1]).resolve()
source = r'''from std import uri

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    assert uri.parse_origin(b"/") == Some(uri.Origin(b"/", None))
    assert uri.parse_origin(b"/?") == Some(uri.Origin(b"/", Some(b"")))
    assert uri.parse_origin(b"//a/../b%2Fc?x=%3F?y/") == Some(uri.Origin(b"//a/../b%2Fc", Some(b"x=%3F?y/")))
    assert uri.valid_path(b"/AZaz09-._~!$&'()*+,;=:@/%FF")
    assert not uri.valid_path(b"/path?")
    for raw in [b"", b"*", b"http://a/", b"x", b"?", b"/#", b"/?q=#", b"/a b", b"/\\", b"/[", b"/x\x00", b"/\xff", b"/%", b"/%1", b"/%4?", b"/?%xy", b"/?a=%0"]:
        assert uri.parse_origin(raw).is_none()
    assert uri.percent_decode(b"+%2b%252F%3f%00") == Some(b"++%2F?\x00")
    assert uri.percent_decode(b"") == Some(b"")
    assert uri.percent_encode(b"") == b""
    for malformed in [b"%", b"%a", b"%AG", b"%zz", b"%A+", b"%00%0"]:
        assert uri.percent_decode(malformed).is_none()
    var values = array.fill(255 as UInt[8], 256)
    for n in range(0 as UInt[8], 255):
        values[n] = n
    val part = values.to_bytes()
    val allowed = b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~!$&'()*+,;=:@/"
    for n in values:
        val byte = n.to_be_bytes()
        val path_ok = allowed.find(byte, 0).is_some()
        assert uri.valid_path(b"/" + byte) == path_ok
        assert uri.parse_origin(b"/?" + byte).is_some() == (path_ok or n == 63)
    val data = b"abc" + part + part + b"~"
    val encoded = uri.percent_encode(data)
    assert uri.percent_decode(encoded) == Some(data)
    assert uri.percent_decode(encoded + b"%").is_none()
    assert uri.parse_origin(b"/" + encoded).is_some()
    stdout.write_bytes(encoded)?
    return Ok(ExitStatus(0))
'''
expected = quote_from_bytes(b"abc" + bytes(range(256)) * 2 + b"~", safe="").encode()
with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "target.lsyn"
    src.write_text(source)
    app = Path(work) / "target"
    subprocess.run([cli, "build", "-O2", src, app], check=True)
    for command in [[cli, "start", src], [cli, "start-jit", src], [app]]:
        assert subprocess.check_output(command) == expected
