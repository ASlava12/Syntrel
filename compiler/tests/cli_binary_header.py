"""BinaryHeader derivation, real frame examples and invalid declarations."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
examples = Path(__file__).resolve().parents[2] / "examples"


def modes(path, expected=b""):
    app = tmp / "app"
    subprocess.run([cli, "build", "-O2", path, app], check=True)
    for command in [[cli, "start", path], [cli, "start-jit", path], [app]]:
        assert subprocess.check_output(command) == expected, command


with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    station = "Север".encode()
    body = (struct.pack(">BI", 1, 0x01020304) + struct.pack("<h", -125)
            + struct.pack(">H", len(station)) + station + struct.pack("<I", 2) + b"\x00\xff")
    modes(examples / "protocol/native.lsyn", b"T1" + struct.pack(">I", len(body)) + body)
    modes(examples / "edge/http/websocket/check.lsyn")
    modes(Path(__file__).resolve().parent / "fixtures/binary_header.lsyn")
    case = tmp / "case.lsyn"
    case.write_text(r'''@derive(BinaryHeader)
@magic(b"\x00\xff\"\n\\")
struct Tagged:
    id: UInt[8]

@derive(BinaryHeader)
struct Test:
    @length(UInt[8])
    tag: Text
    @length(UInt[64])
    data: Bytes

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val tag = b"\x00\xff\"\n\\"
    assert encode_Tagged(Tagged(7)) == Some(tag + b"\x07")
    assert scan_Tagged(tag + b"\x07") == Ok(Some((Tagged(7), 6)))
    assert scan_Tagged(b"xx" + tag + b"\x07", 2, 6) == Ok(Some((Tagged(7), 8)))
    assert scan_Tagged(tag, max_bytes = 5) == Err(TaggedReadError.TooLarge)
    assert scan_Tagged(b"x") == Err(TaggedReadError.BadMagic)
    assert scan_Tagged(b"x" + tag) == Err(TaggedReadError.BadMagic)
    for i in range(0 as UInt[64], 6 as UInt[64]):
        assert scan_Tagged(tag[:i]) == Ok(None)
    val value = Test("Я", b"x")
    val raw = b"\x02\xd0\xaf\x00\x00\x00\x00\x00\x00\x00\x01x"
    assert encode_Test(value) == Some(raw)
    assert read_Test(raw + raw) == Some((value, 12))
    assert scan_Test(raw + raw, 12, 12) == Ok(Some((value, 24)))
    assert scan_Test(raw + raw, 0, 12) == Ok(Some((value, 12)))
    assert scan_Test(raw, 12) == Ok(None)
    assert scan_Test(raw, 13) == Err(TestReadError.InvalidStart)
    assert scan_Test(raw, 18446744073709551615, 0) == Err(TestReadError.InvalidStart)
    assert scan_Test(raw[:11], max_bytes = 11) == Err(TestReadError.TooLarge)
    assert scan_Test(raw[:11], max_bytes = 12) == Ok(None)
    assert scan_Test(b"", max_bytes = 0) == Err(TestReadError.TooLarge)
    assert scan_Test(b"\x00\xff\xff\xff\xff\xff\xff\xff\xff") == Err(TestReadError.TooLarge)
    # The relative span fits UInt[64] but the absolute end would wrap.
    assert scan_Test(b"x\x00\xff\xff\xff\xff\xff\xff\xff\xf6", 1) == Err(TestReadError.TooLarge)
    assert scan_Test(b"ab\x02\xd0", 2) == Ok(None)
    assert scan_Test(b"ab\x02a\xff", 2) == Err(TestReadError.InvalidUtf8(4))
    assert scan_Test(b"ab\x02a\xff", 2, 2) == Err(TestReadError.TooLarge)
    assert scan_Test(b"\x00\x00\x00\x00\x00\x00\x00\x00\x00") == Ok(Some((Test("", b""), 9)))
    assert read_Test(b"\x01\xff\x00\x00\x00\x00\x00\x00\x00\x00") == None
    assert read_Test(b"\x00\xff\xff\xff\xff\xff\xff\xff\xff") == None
    for i in range(0 as UInt[64], raw.byte_length()):
        assert read_Test(raw[:i]) == None
        assert scan_Test(raw + raw[:i], 12, 12) == Ok(None)
    var text = "a"
    for i in range(0 as UInt[64], 8 as UInt[64]):
        text = text + text
    assert encode_Test(Test(text, b"")) == None
    return Ok(ExitStatus(0))
''')
    modes(case)
    for fields in [
        "pass", "x: UInt[7]", "x: UInt[4]\ny: UInt[5]", "x: UInt[1]\ny: UInt[8]",
        "x: Int[4]\ny: UInt[4]", "x: UInt[9]", "x: Option[UInt[8]]",
        "x: UInt[8]\n@when(x, 256)\ny: Option[UInt[16]]",
        "@when(x, 1)\ny: Option[UInt[8]]\nx: UInt[8]",
        "x: Int[8]\n@when(x, 1)\ny: Option[UInt[16]]",
        "x: UInt[8]\n@when(x, 0)\ny: UInt[16]",
        "x: UInt[8]\n@when(x, 0)\ny: Option[UInt[8]]\n@when(y, 1)\nz: Option[UInt[8]]",
        "x: Text", "@length(Int[8])\nx: Bytes", "@length(UInt[8])\nx: UInt[8]",
        "@little_endian\n@little_endian\nx: UInt[16]", "var x: UInt[8]", "x: UInt[8] = 0",
    ]:
        case.write_text("@derive(BinaryHeader)\nstruct Bad:\n    " + fields.replace("\n", "\n    ") + "\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (fields, result.stderr)

    for attrs in ['@magic(b"x")', '@derive(BinaryHeader)\n@magic(b"")',
                  '@magic(b"x")\n@magic(b"y")\n@derive(BinaryHeader)']:
        case.write_text(attrs + "\nstruct Bad:\n    id: UInt[8]\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, result.stderr
