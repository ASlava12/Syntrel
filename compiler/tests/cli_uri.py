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
    val auth = uri.Authority(Some(b"a:b"), b"[2001:DB8::1]", Some(b"0080"))
    val full = uri.Reference(Some(b"HttP"), Some(auth), b"/a%2fb", Some(b"q?"), Some(b"f/?"))
    assert uri.parse_reference(b"HttP://a:b@[2001:DB8::1]:0080/a%2fb?q?#f/?") == Some(full)
    assert uri.parse_absolute(b"http://a/#").is_none()
    assert uri.parse_absolute(b"//a").is_none()
    assert uri.parse_absolute(b"mailto:user@example.org") == Some(uri.Reference(Some(b"mailto"), None, b"user@example.org", None, None))
    assert uri.parse_reference(b"//@:?#") == Some(uri.Reference(None, Some(uri.Authority(Some(b""), b"", Some(b""))), b"", Some(b""), Some(b"")))
    assert uri.parse_reference(b"file:///tmp") == Some(uri.Reference(Some(b"file"), Some(uri.Authority(None, b"", None)), b"/tmp", None, None))
    assert uri.parse_reference(b"a/b:c") == Some(uri.Reference(None, None, b"a/b:c", None, None))
    for raw in [b"", b"?", b"#", b"?#", b"g:h", b"./g", b"../", b"//g", b"/a:b", b"?a:b", b"#a:b", b"./x:y", b"foo:", b"urn:isbn:123", b"git+ssh://me@server:22/x", b"//a%2fb:99999", b"http://[v1.a:]/", b"//[Vf.test]", b"http://[::ffff:192.0.2.1]/?a#b", b"data:,a%20b"]:
        match uri.parse_reference(raw):
            case Some(parsed):
                assert uri.compose(parsed) == raw
            case None:
                assert false
    for raw in [b"1x:a", b"+a:b", b":", b"a%20:b", b"f:o#x#y", b"//a@@b", b"//:abc", b"//[::1", b"//[1::2::3]", b"//[v.a]", b"//[v1.]", b"//[::1]extra", b"http://a:4x/", b"//h%xx/", b"//u%2@h", b"a:b?%", b"a:b#%GG", b"/a b", b"//[::1%25zone]"]:
        assert uri.parse_reference(raw).is_none()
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
