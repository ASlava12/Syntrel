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
    # Surround each target with bytes that must never complete an escape,
    # trigger a fragment, or become part of a path or query.
    for value in [b"/", b"/?", b"/a%3Fb?x=%2F?/", b"//a?/?", b"/a%FF", b"/?%26"]:
        val envelope = b"!!" + value + b"#more"
        val target = borrow envelope[2:2 + value.byte_length()]
        assert uri.parse_origin_range(target) == uri.parse_origin(value)
        match uri.parse_origin(value):
            case Some(parts):
                assert uri.origin_path_end(target) == Some(parts.path.byte_length())
                assert uri.origin_path(target) == parts.path.decode_utf8().ok()
            case None:
                assert false
    for value in [b"", b"x", b"/%", b"/%2", b"/a?x=%", b"/a?x=%2", b"/a?x=#", b"/a?x=\\xff"]:
        val envelope = b"!" + value + b"41"
        val target = borrow envelope[1:1 + value.byte_length()]
        assert uri.origin_path_end(target).is_none()
        assert uri.origin_path(target).is_none()
        assert uri.parse_origin_range(target).is_none()
    val packet = b"!host:80/a%2Fb?x=1#"
    val tail = borrow packet[1:18]
    assert uri.authority_path_bounds(tail) == Some((7, 13))
    val no_path = borrow packet[1:8]
    assert uri.authority_path_bounds(no_path) == Some((7, 7))
    val fragment = borrow packet[1:]
    assert uri.authority_path_bounds(fragment) == None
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
        val wrapped = b" /?" + byte + b"41"
        val bounded = borrow wrapped[1:4]
        assert uri.origin_path(bounded).is_some() == (path_ok or n == 63)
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
    src.write_text('''from std import uri
function split(borrow data: Bytes) -> Option[UInt[64]]:
    val target = borrow data[1:data.byte_length() - 1]
    return uri.origin_path_end(target)
assert split(b" /a%2Fb?x#") == Some(6)
assert uri.parse_origin(b"/abc") == Some(uri.Origin(b"/abc", None))
''')
    subprocess.check_output([cli, 'check', '--no-blob-copy', 'split', src])
    for mode in ("start", "start-jit"):
        output = subprocess.run([cli, mode, "--data-cost", src], capture_output=True, check=True)
        assert b"Bytes slice" not in output.stderr, output.stderr
    src.write_text(source)
    app = Path(work) / "target"
    subprocess.run([cli, "build", "-O2", src, app], check=True)
    for command in [[cli, "start", src], [cli, "start-jit", src], [app]]:
        assert subprocess.check_output(command) == expected

# RFC 3986 section 5.4. Use the strict interpretation for http:g.
base = "http://a/b/c/d;p?q"
site = "http://a"
here = site + "/b/c/"
vectors = {
    "g:h": "g:h", "g": here + "g", "./g": here + "g", "g/": here + "g/",
    "/g": site + "/g", "//g": "http://g", "?y": here + "d;p?y",
    "g?y": here + "g?y", "#s": base + "#s", "g#s": here + "g#s",
    "g?y#s": here + "g?y#s", ";x": here + ";x", "g;x": here + "g;x",
    "g;x?y#s": here + "g;x?y#s", "": base, ".": here, "./": here,
    "..": site + "/b/", "../": site + "/b/", "../g": site + "/b/g",
    "../..": site + "/", "../../": site + "/", "../../g": site + "/g",
    "../../../g": site + "/g", "../../../../g": site + "/g",
    "/./g": site + "/g", "/../g": site + "/g",
    "g.": here + "g.", ".g": here + ".g", "g..": here + "g..", "..g": here + "..g",
    "./../g": site + "/b/g", "./g/.": here + "g/", "g/./h": here + "g/h",
    "g/../h": here + "h", "g;x=1/./y": here + "g;x=1/y", "g;x=1/../y": here + "y",
    "g?y/./x": here + "g?y/./x", "g?y/../x": here + "g?y/../x",
    "g#s/./x": here + "g#s/./x", "g#s/../x": here + "g#s/../x", "http:g": "http:g",
}
assert len(vectors) == 42
checks = [(base, ref, expected) for ref, expected in vectors.items()] + [
    (base, "?", here + "d;p?"), (base, "#", base + "#"), (base + "#old", "", base),
    (base, "//example.org/a/../b?", "http://example.org/b?"),
    (base, "a//b/../c", here + "a//c"), (base, "a//../c", here + "a/c"),
    (base, "../%2e%2E/a%2Fb", site + "/b/%2e%2E/a%2Fb"),
    (base, "x:a/../b", "x:/b"), ("x:", "path", "x:path"),
    ("x:a/b", "next", "x:a/next"), ("x:a", "next", "x:next"),
    ("x:/a/b", "..//host", "x:/.//host"), ("file://", "a", "file:///a"),
    ("https://[::1]:443", "item", "https://[::1]:443/item"),
    ("https://a/b/./c?q", "?new", "https://a/b/./c?new"),
    (base, "a/" * 512 + "../" * 512 + "end", here + "end"),
]
resolution = r'''from std import uri

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    assert uri.resolve(b"relative", b"next").is_none()
    assert uri.resolve(b"http://a", b"/bad%").is_none()
    assert uri.resolve(b"http://[bad]", b"ok").is_none()
    var i: UInt[64] = 0
    while i < args.length():
        val base = args[i].encode_utf8()
        val ref = args[i + 1].encode_utf8()
        val result = uri.resolve(base, ref)
        if case Some(root) = uri.parse_reference(base):
            if case Some(link) = uri.parse_reference(ref):
                assert uri.resolve_reference(root, link) == uri.parse_reference(result.value_or(b""))
        stdout.write_line(result.value_or(b"invalid").decode_utf8().ok().value_or("bad"))?
        i += 2
    return Ok(ExitStatus(0))
'''
with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "resolve.lsyn"
    src.write_text(resolution)
    app = Path(work) / "resolve"
    subprocess.run([cli, "build", "-O2", src, app], check=True)
    inputs = [part for root, ref, _ in checks for part in (root, ref)]
    for command in [[cli, "start", src], [cli, "start-jit", src], [app]]:
        lines = subprocess.check_output([*command, *inputs], text=True).splitlines()
        assert len(lines) == len(checks)
        for (root, ref, expected), actual in zip(checks, lines):
            assert actual == expected, (command, root, ref, expected, actual)
