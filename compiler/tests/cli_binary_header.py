"""BinaryHeader derivation, real frame examples and invalid declarations."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

cli = Path(sys.argv[1]).resolve()
examples = Path(__file__).resolve().parents[2] / "examples"


def modes(path, expected=b"", options=()):
    app = tmp / "app"
    subprocess.run([cli, "build", "-O2", *options, path, app], check=True)
    for command in [[cli, "start", *options, path], [cli, "start-jit", *options, path], [app]]:
        assert subprocess.check_output(command) == expected, command


with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    station = "Север".encode()
    body = (struct.pack(">BI", 1, 0x01020304) + struct.pack("<h", -125)
            + struct.pack(">H", len(station)) + station + struct.pack("<I", 2) + b"\x00\xff")
    modes(examples / "protocol/native.lsyn", b"T1" + struct.pack(">I", len(body)) + body)
    modes(examples / "edge/http/websocket/check.lsyn")
    modes(examples / "edge/http/websocket/session_check.lsyn",
          options=("--list-work-bytes", "262144"))
    modes(Path(__file__).resolve().parent / "fixtures/header_bit_fields.lsyn")
    modes(Path(__file__).resolve().parent / "fixtures/binary_header.lsyn")
    modes(Path(__file__).resolve().parent / "fixtures/header_buffer.lsyn")
    modes(Path(__file__).resolve().parent / "fixtures/header_probes.lsyn")
    modes(Path(__file__).resolve().parent / "fixtures/header_memory.lsyn",
          options=("--blob-live-bytes", "240000"))
    modes(Path(__file__).resolve().parent / "fixtures/uleb_frames.lsyn")
    pairs = Path(__file__).resolve().parent / "fixtures/uleb_pairs.lsyn"
    subprocess.run([cli, "build", "-O2", pairs, tmp / "pairs"], check=True)
    subprocess.run([tmp / "pairs"], check=True)
    case = tmp / "case.lsyn"
    # All 256 packed headers against lengths 0..32, including every short prefix.
    payload = Path(__file__).resolve().parent / "fixtures/header_payload.lsyn"
    assert b"length mismatch" in subprocess.check_output([cli, "prove", payload, "Wire"])
    modes(payload)
    prefix = Path(__file__).resolve().parent / "fixtures/header_prefix.lsyn"
    for file, name in [(prefix, "Tiny"), (prefix, "Large"),
                       (examples / "protocol/header_bench.lsyn", "Record"),
                       (examples / "protocol/header_nested.lsyn", "Item")]:
        proof = subprocess.check_output([cli, "prove", file, name])
        assert b"length overflow" in proof
        assert b"arbitrary input bytes" in proof
    modes(prefix, b"\xff" + b"x" * 255 + b"".join(
        struct.pack("<H", n) + b"x" * n + b"*" for n in (0, 1, 255, 256, 258, 65535)))
    modes(Path(__file__).resolve().parent / "fixtures/body_length.lsyn")
    modes(Path(__file__).resolve().parent / "fixtures/frame_length.lsyn")
    modes(Path(__file__).resolve().parent / "fixtures/header_bounds.lsyn")
    modes(examples / "protocol/header_nested.lsyn")
    (tmp / "widths.lsyn").write_text("""module widths
public const WIDTH = 2
@derive(BinaryHeader)
@magic(b"Z")
public struct Dimension:
    size: UInt[8]
""")
    case.write_text(r"""from widths import Dimension as Size, WIDTH
@derive(BinaryHeader)
struct Envelope:
    meta: Size
    @length(meta.size)
    text: Bytes
    code: Array[UInt[8], WIDTH]
    @body_length
    n: UInt[8]

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    var d = decoder_Envelope()
    val header = Envelope(Size(2), b"hi", Array(65, 66), 1)
    assert d.push(b"Z\x02hiA") == Ok(None)
    assert d.push(b"B\x01!") == Ok(Some((header, b"!", b"")))
    return Ok(ExitStatus(0))
""")
    modes(case)
    # A caller in another module sees the inferred defaults as well.
    contract, entry = case.read_text().split("@entry")
    (tmp / "envelope.lsyn").write_text("module envelope\n" + contract.replace("struct Envelope", "public struct Envelope"))
    case.write_text("from widths import Dimension as Size\nimport envelope\n@entry" +
                    entry.replace("decoder_Envelope()", "envelope.decoder_Envelope()")
                    .replace("= Envelope(", "= envelope.Envelope("))
    modes(case)
    for field in ["@length(UInt[64])\ndata: Bytes", "@length(n * 2)\ndata: Bytes",
                  "@length(n + 1)\ndata: Bytes", "@count(n)\ndata: List[UInt[16]]",
                  "@length(n)\ndata: Bytes", "@count(n)\ndata: List[Child]"]:
        source = ("@derive(BinaryHeader)\nstruct Child:\n    code: UInt[16]\n\n"
                  "@derive(BinaryHeader)\nstruct Test:\n    @body_length\n    n: UInt[64]\n    "
                  + field.replace("\n", "\n    ") + "\n\n@entry\nfunction main() -> ExitStatus:\n"
                  "    var d = decoder_Test()\n    assert d.is_empty()\n    return ExitStatus(0)\n")
        case.write_text(source)
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_ARGUMENT" in result.stderr and b"max_header" in result.stderr, result.stderr
        case.write_text(source.replace("decoder_Test()", "decoder_Test(1, 64)"))
        subprocess.run([cli, "check", case], check=True, stdout=subprocess.PIPE)
    for fields in ["n: Int[32]", "@frame_length\nn: UInt[8]", "@body_length\nn: UInt[16]",
                   "n: UInt[8]\n@body_length\nm: UInt[8]", "n: UInt[8]\n@rest\nbody: Bytes",
                   "n: UInt[16]\n@when(n, 2)\nv: Option[UInt[8]]",
                   "n: UInt[16]\n@count(n)\nv: List[UInt[8]]",
                   "n: UInt[16]\n@length(n - 2)\nv: Bytes"]:
        case.write_text("@derive(BinaryHeader)\nstruct Bad:\n    @frame_length\n    "
                        + fields.replace("\n", "\n    ") + "\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (fields, result.stderr)
    for fields in ["n: Int[32]", "n: UInt[72]", "n: Bytes", "@body_length\nn: UInt[8]",
                   "n: UInt[8]\n@body_length\nm: UInt[8]", "n: UInt[8]\n@rest\nbody: Bytes",
                   "@when(flag, 1)\nn: Option[UInt[8]]"]:
        case.write_text("@derive(BinaryHeader)\nstruct Bad:\n    flag: UInt[8]\n    @body_length\n    "
                        + fields.replace("\n", "\n    ") + "\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (fields, result.stderr)
    case.write_text("@derive(LengthPrefix)\nstruct Bad:\n    @body_length\n    n: UInt[32]\n")
    result = subprocess.run([cli, "check", case], capture_output=True)
    assert result.returncode and b"E_DERIVE" in result.stderr, result.stderr

    # Independent byte vectors for every supported width and byte order.
    headers = ["module prefixes\nconst binary_length_reader = 7\n"]
    checks = ["import prefixes\nfrom std.reader import TaggedError\n@entry\nfunction main() -> Result[ExitStatus, ConsoleError]:"]
    for width in range(1, 9):
        for little in (False, True):
            name = f"Len{width}{'LE' if little else 'BE'}"
            magic = b'\x00"\n\\\xff' if little else b""
            signature = r'@magic(b"\x00\"\n\\\xff")' + "\n" if magic else ""
            order = "    @little_endian\n" if little else ""
            headers.append(f"@derive(LengthPrefix)\n{signature}public struct {name}:\n"
                           f"{order}    count: UInt[{width * 8}]\n")
            raw = magic + (3).to_bytes(width, "little" if little else "big")
            vector = "".join(f"\\x{b:02x}" for b in raw)
            checks.append(f'''
    val header{name} = b"{vector}"
    assert prefixes.encode_{name}(prefixes.{name}(3)) == Some(header{name})
    var d{name} = prefixes.decoder_{name}(max_bytes = 3)
    val packet{name} = header{name} + b"abc"
    assert prefixes.frame_{name}(b"abc", 3) == Some(packet{name})
    assert prefixes.frame_{name}(b"abc", 2) == None
    val batch{name} = b"!" + packet{name} + b"tail"
    assert prefixes.scan_frame_{name}(batch{name}, 1, 3) == Ok(Some((b"abc", packet{name}.byte_length() + 1)))
    assert prefixes.scan_frame_{name}(header{name}, max_bytes = 2) == Err(prefixes.{name}ReadError.TooLarge)
    for split in range(0 as UInt[64], packet{name}.byte_length()):
        assert prefixes.scan_frame_{name}(packet{name}[:split]) == Ok(None)
        assert d{name}.push(packet{name}[:split]) == Ok(None)
        assert d{name}.push(packet{name}[split:] + b"x") == Ok(Some((b"abc", b"x")))
        assert d{name}.is_empty()
    var small{name} = prefixes.decoder_{name}(2)
    assert small{name}.push(header{name}) == Err(TaggedError.TooLong)
    assert small{name}.is_empty()''')
    checks.append(r"""
    assert prefixes.scan_frame_Len8BE(b"\xff\xff\xff\xff\xff\xff\xff\xff") == Err(prefixes.Len8BEReadError.TooLarge)
    assert prefixes.scan_frame_Len8BE(b"\xff\xff\xff\xff\xff\xff\xff\xf7") == Ok(None)
    assert prefixes.scan_frame_Len8LE(b"X") == Err(prefixes.Len8LEReadError.BadMagic)
    assert prefixes.scan_frame_Len1BE(b"", 1) == Err(prefixes.Len1BEReadError.InvalidStart)
    assert prefixes.scan_frame_Len1BE(b"\x00", max_bytes = 0) == Ok(Some((b"", 1)))
    var bounded = prefixes.decoder_Len8BE(12)
    assert bounded.push(b"\xff\xff\xff\xff\xff\xff\xff\xff") == Err(TaggedError.TooLong)
    var tagged = prefixes.decoder_Len8LE()
    assert tagged.push(b"X") == Err(TaggedError.InvalidMagic)
    var empty = prefixes.decoder_Len1BE()
    assert prefixes.frame_Len1BE(b"", 0) == Some(b"\x00")
    assert empty.push(b"\x00") == Ok(Some((b"", b"")))
    var body = b"x"
    for i in range(0, 8):
        body = body + body
    assert prefixes.frame_Len1BE(body[:255]) == Some(b"\xff" + body[:255])
    assert prefixes.frame_Len1BE(body) == None""")
    checks.append("    return Ok(ExitStatus(0))\n")
    (tmp / "prefixes.lsyn").write_text("\n".join(headers))
    case.write_text("\n".join(checks))
    modes(case)

    for fields in ["n: Int[32]", "n: UInt[7]", "n: UInt[72]", "n: UInt[32]\n    m: UInt[8]",
                   "@uleb128\n    @little_endian\n    n: UInt[32]", "@prefix_int\n    n: UInt[32]", "n: Bytes"]:
        case.write_text(f"@derive(LengthPrefix)\nstruct Bad:\n    {fields}\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (fields, result.stderr)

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
    # Independent byte layouts from RFC 5905, RFC 1035/4035 and RFC 1928.
    ntp = struct.pack(">BBbb11I", 0xa4, 2, 6, -20, 65537, 32768, 0x01020304, *range(1, 9))
    dns = struct.pack(">6H", 0x1234, 0x85b3, 1, 0, 2, 1)
    modes(examples / "protocol/standards/check.lsyn", ntp + dns + bytes.fromhex("05 02 00 02 05 02"))
    batch = (b"T2" + struct.pack(">HB", 1, len(station)) + station + struct.pack(">H", 2)
             + struct.pack(">I", 2) + struct.pack("<h", -3)
             + struct.pack(">I", 65536) + struct.pack("<h", 25) + struct.pack("<BHH", 2, 4, 5))
    modes(examples / "protocol/batch.lsyn", batch)
    (tmp / "inner.lsyn").write_text(r'''module inner
@derive(BinaryHeader)
@magic(b"V")
public struct Value:
    @length(UInt[8])
    label: Text
''')
    case.write_text(r'''import inner

@derive(BinaryHeader)
struct Envelope:
    first: inner.Value
    @count(UInt[8])
    values: List[inner.Value]
    @count(UInt[64])
    @little_endian
    numbers: List[Int[16]]
    @body_length
    last: UInt[8]

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val first = inner.Value("a")
    val value = Envelope(first, [inner.Value(""), inner.Value("Я")], [-1, 4660], 9)
    val raw = b"V\x01a\x02V\x00V\x02\xd0\xaf\x02\x00\x00\x00\x00\x00\x00\x00\xff\xff\x34\x12\x09"
    val payload = b"123456789"
    assert frame_Envelope(payload, first, [inner.Value(""), inner.Value("Я")], [-1, 4660]) == Some(raw + payload)
    assert encode_Envelope(value) == Some(raw)
    val size = raw.byte_length()
    assert scan_Envelope(raw + raw, size, size) == Ok(Some((value, size + size)))
    for i in range(0 as UInt[64], size):
        assert scan_Envelope(raw + raw[:i], size, size) == Ok(None)
        assert scan_Envelope(raw + raw, size, i) == Err(EnvelopeReadError.TooLarge)
    assert scan_Envelope(b"xxV\x01a\x02V\x00V\x02a\xff", 2) == Err(EnvelopeReadError.InvalidUtf8(11))
    assert scan_Envelope(b"V\x01a\x01X") == Err(EnvelopeReadError.BadMagic)
    assert scan_Envelope(b"V\x01a\xff", 0, 100) == Err(EnvelopeReadError.TooLarge)
    assert scan_Envelope(b"V\x01a\x00\x00\x00\x00\x00\x00\x00\x00\x80") == Err(EnvelopeReadError.TooLarge)
    # The inline UInt[64] count must still be compared by division.
    val top: UInt[64] = ~0
    val prefix = b"V\x01a\x00"
    val last_count = (top - 12) // 2
    assert scan_Envelope(prefix + last_count.to_le_bytes()) == Ok(None)
    assert scan_Envelope(prefix + (last_count + 1).to_le_bytes()) == Err(EnvelopeReadError.TooLarge)
    val empty = Envelope(first, [], [], 255)
    val encoded = encode_Envelope(empty).value_or(b"")
    assert read_Envelope(encoded) == Some((empty, 13))
    var items = [first]
    for i in range(0 as UInt[64], 8 as UInt[64]):
        items = items + items
    assert encode_Envelope(Envelope(first, items, [], 0)) == None
    return Ok(ExitStatus(0))
''')
    modes(case)
    case.write_text(case.read_text().replace("import inner", "from inner import Value as Sample")
                    .replace("inner.Value", "Sample").replace("first:", "binary_import_Sample:"))
    modes(case)
    # RFC 826 and RFC 3550. Independent goldens, no network traffic.
    arp = struct.pack("!HHBBH6s4s6s4s", 1, 0x0800, 6, 4, 1, bytes.fromhex("020000000001"),
                      bytes([192, 0, 2, 1]), bytes(6), bytes([198, 51, 100, 2]))
    rtp = struct.pack("!BBHIIIIHHI", 0xb2, 0xe0, 65535, 0x01020304, 42,
                      0x11223344, 0x55667788, 0x1234, 1, 0xdeadbeef) + b"test\x00\x02"
    ethernet = struct.pack("!6s6sH", bytes([255]) * 6, bytes.fromhex("020000000001"), 0x0806)
    modes(examples / "protocol/standards/sizes_check.lsyn", ethernet + arp + rtp)
    # Outer S-tag, inner C-tag, ARP request and padding. Include both
    # address fields and padding when computing the Ethernet FCS.
    tags = struct.pack("!HHHH", 0x88a8, (5 << 13) | (1 << 12) | 100, 0x8100, (3 << 13) | 4094)
    frame = ethernet[:12] + tags + ethernet[12:] + arp + bytes(10)
    modes(examples / "protocol/standards/ethernet_check.lsyn",
          frame + struct.pack("<I", zlib.crc32(frame)))
    # One independent stream covers short, exact and over-minimum frames.
    addresses = bytes.fromhex("020000000002020000000001")
    customer = struct.pack("!HH", 0x8100, (3 << 13) | 37)
    service = struct.pack("!HH", 0x88a8, (1 << 13) | (1 << 12) | 7)

    def with_fcs(raw):
        padded = raw.ljust(60, bytes(1))
        return padded + struct.pack("<I", zlib.crc32(padded))

    frames = []
    for stack in (b"", customer, service + customer, service + customer * 2):
        prefix = addresses + stack + struct.pack("!H", 0x88b5)
        minimum = 60 - len(prefix)
        for size in (0, minimum - 1, minimum, minimum + 1):
            frames.append(with_fcs(prefix + bytes([0xab]) * size))
    ip4 = struct.pack("!BBHHHBBHII", 0x46, 0, 36, 0x1234, 0x4000, 64, 17, 0x3a5d, 0xc0000201, 0xc6336402)
    ip4 += bytes.fromhex("01010000") + struct.pack("!HHHH", 12345, 9000, 12, 0) + b"ok\x00\x00"
    frames.append(with_fcs(addresses + bytes.fromhex("0800") + ip4 + b"0123456789"))
    ip6 = struct.pack("!IHBB", 6 << 28, 2, 253, 64)
    ip6 += bytes.fromhex("20010db8000000000000000000000001 20010db8000000000000000000000002")
    frames.append(addresses + customer + bytes.fromhex("86dd") + ip6 + b"z\x00")
    modes(examples / "protocol/standards/lan_check.lsyn", b"".join(frames))

    def internet_checksum(data):
        if len(data) % 2:
            data += b"\0"
        total = sum(word for word, in struct.iter_unpack("!H", data))
        while total >> 16:
            total = (total & 65535) + (total >> 16)
        return struct.pack("!H", 65535 - total)

    addresses = bytes.fromhex("c0000201 c6336402")
    prefix = struct.pack("!HHH", 12345, 9000, 11)
    message = prefix + b"\0\0abc"
    pseudo4 = addresses + struct.pack("!HH", 17, 11)
    pseudo6 = bytes.fromhex("20010db8" + "00"*11 + "01" + "20010db8" + "00"*11 + "02") + struct.pack("!II", 11, 17)
    wire4 = prefix + internet_checksum(pseudo4 + message) + b"abc"
    wire6 = prefix + internet_checksum(pseudo6 + message) + b"abc"

    def ip_packet(lead, payload, options=b""):
        header = bytes.fromhex(lead) + b"\0\0" + addresses + options
        return header[:10] + internet_checksum(header) + header[12:] + payload

    complete = ip_packet("4600 0023 002a 4000 4011", wire4, b"\1\1\0\0")
    fragment = ip_packet("4500 001c 002a 2000 4011", wire4[:8])
    expected_packets = complete + wire6 + bytes.fromhex("ffd7 0004 0008 ffff") + fragment
    limits = examples / "protocol/standards/udp_limits.lsyn"
    subprocess.run([cli, "build", "-O2", limits, tmp / "udp_limits"], check=True)
    subprocess.run([tmp / "udp_limits"], check=True)
    modes(examples / "protocol/standards/checksum_check.lsyn", expected_packets)

    payload = b"abcdefghijk"
    prefix = struct.pack("!HHH", 12345, 9000, 8 + len(payload))
    pseudo = addresses + struct.pack("!HH", 17, 8 + len(payload))
    check = internet_checksum(pseudo + prefix + b"\0\0" + payload)
    reconstructed = ip_packet("46ab 002b 002a 0000 4011", prefix + check + payload, b"\1\1\0\0")
    modes(examples / "protocol/standards/reassembly_check.lsyn", reconstructed)
    modes(examples / "protocol/standards/reassembly_limit.lsyn")
    stream_header = struct.pack("!BBHHHBBHII", 0x45, 0, 39, 42, 0, 64, 17, 0, 1, 2)
    stream_packet = stream_header[:10] + internet_checksum(stream_header) + stream_header[12:] + b"12345678abcdefghend"
    modes(examples / "protocol/standards/ipv4_stream_check.lsyn", stream_packet)
    # The size name overlaps a generated local. Resolve it in module scope.
    case.write_text(r'''const cursor: UInt[64] = 4097

@derive(BinaryHeader)
struct Wide:
    prefix: Array[UInt[8], cursor]
    tail: UInt[8]

val packet = Wide(array.fill(97), 42)
val raw = encode_Wide(packet).value_or(b"")
assert raw.byte_length() == 4098
assert raw[4096] == 97
assert raw[4097] == 42
assert scan_Wide(b"", max_bytes = 4096) == Err(WideReadError.TooLarge)
assert scan_Wide(raw[:4096]) == Ok(None)
assert read_Wide(raw) == Some((packet, 4098))
''')
    modes(case)
    case.write_text(r'''@derive(BinaryHeader)
struct Empty:
    data: Array[UInt[8], 0]

@derive(BinaryHeader)
struct Group:
    @count(UInt[8])
    elements: List[Empty]

val blank = Empty(array.fill(0))
assert read_Empty(b"") == Some((blank, 0))
assert encode_Group(Group([blank])) == None
assert scan_Group(b"\x01") == Err(GroupReadError.InvalidSize)
assert encode_Group(Group([])) == Some(b"\x00")
assert scan_Group(b"\x01x") == Err(GroupReadError.InvalidSize)
''')
    modes(case)
    case.write_text(r'''const WIDTH = 2
@derive(BinaryHeader)
struct Test:
    flags: UInt[8]
    @when(flags, 1)
    tag: Option[Array[UInt[8], WIDTH + 1]]
    empty: Array[UInt[8], 0]
    @rest
    rest: Bytes
val yes = Test(1, Some(Array(1, 2, 3)), array.fill(0), b"X")
val no = Test(0, None, array.fill(0), b"X")
assert encode_Test(yes) == Some(b"\x01\x01\x02\x03X")
assert encode_Test(no) == Some(b"\x00X")
assert encode_Test(Test(1, None, array.fill(0), b"X")) == None
assert encode_Test(Test(0, yes.tag, array.fill(0), b"")) == None
assert read_Test(b"\x01\x01\x02\x03X") == Some((yes, 5))
assert read_Test(b"\x00X") == Some((no, 2))
assert scan_Test(b"\x01ab", 0, 3) == Err(TestReadError.TooLarge)
assert scan_Test(b"\x01ab", 0, 4) == Ok(None)
assert scan_Test(b"\x01abc", 0, 4, 3) == Err(TestReadError.TooLarge)
''')
    modes(case)
    case.write_text(r'''from inner import Value as Sample

@derive(BinaryHeader)
struct Fields:
    @little_endian
    width: UInt[16]
    total: UInt[8]
    @length(width)
    label: Text
    @count(total)
    rows: List[Sample]
    @length(width)
    rest: Bytes
    @count(total)
    @little_endian
    ids: List[UInt[16]]
    @when(total, 1)
    extra: Option[Sample]

@derive(BinaryHeader)
struct Big:
    n: UInt[64]
    @length(n)
    data: Bytes

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val row = Sample("x")
    val value = Fields(2, 1, "Я", [row], b"ab", [0x1234], Some(row))
    val raw = b"\x02\x00\x01\xd0\xafV\x01xab\x34\x12V\x01x"
    assert encode_Fields(value) == Some(raw)
    assert scan_Fields(raw + raw, 15, 15) == Ok(Some((value, 30)))
    assert scan_Fields(raw + raw[:14] + b"\xff", 15) == Err(FieldsReadError.InvalidUtf8(29))
    assert scan_Fields(raw[:12] + b"!", 0) == Err(FieldsReadError.BadMagic)
    for i in range(0 as UInt[64], 15 as UInt[64]):
        assert scan_Fields(raw[:i]) == Ok(None)
        assert scan_Fields(raw, max_bytes = i) == Err(FieldsReadError.TooLarge)
    assert encode_Fields(Fields(1, 1, "Я", [row], b"a", [0], Some(row))) == None
    assert encode_Fields(Fields(2, 1, "Я", [], b"ab", [0], Some(row))) == None
    assert encode_Fields(Fields(2, 1, "Я", [row], b"ab", [], Some(row))) == None
    assert encode_Fields(Fields(0, 0, "", [], b"", [], None)) == Some(b"\x00\x00\x00")
    assert scan_Big(b"\xff\xff\xff\xff\xff\xff\xff\xff") == Err(BigReadError.TooLarge)
    return Ok(ExitStatus(0))
''')
    modes(case)
    case.write_text("struct Plain:\n    id: UInt[8]\n@derive(BinaryHeader)\nstruct Outer:\n    item: Plain\n")
    result = subprocess.run([cli, "check", case], capture_output=True)
    assert result.returncode and b"E_DERIVE" in result.stderr, result.stderr
    for fields in [
        "x: Array[UInt[16], 2]", "x: Array[Int[8], 3]",
        "a: UInt[4]\nx: Array[UInt[8], 4]\nb: UInt[4]",
        "@length(UInt[8])\nx: Array[UInt[8], 4]",
        "@little_endian\nx: Array[UInt[8], 4]",
        "@count(UInt[8])\nx: Array[UInt[8], 4]",
        "@rest\nx: Array[UInt[8], 4]",
        "@length(x)\nx: Bytes", "@count(n)\nitems: List[UInt[16]]\nn: UInt[8]",
        "n: Int[8]\n@length(n)\nx: Text", "n: UInt[8]\n@count(n)\nx: Bytes",
        "n: UInt[8]\n@length(n)\n@length(UInt[16])\nx: Text",
        "n: UInt[8]\n@count(UInt[8])\n@count(n)\nx: List[UInt[16]]",
        "n: UInt[8]\n@when(n, 1)\nk: Option[UInt[16]]\n@count(k)\nx: List[UInt[16]]",
        "n: UInt[8]\n@little_endian\n@length(n)\nx: Text",
        "x: List[UInt[8]]", "@count(UInt[8])\nx: UInt[8]", "@count(UInt[8])\nx: List[UInt[3]]",
        "@count(UInt[8])\nx: List[Text]", "@count(Int[16])\nx: List[UInt[8]]",
        "@count(UInt[8])\n@count(UInt[8])\nx: List[UInt[8]]",
        "@count(UInt[8])\n@length(UInt[8])\nx: List[UInt[8]]",
        "@uleb128\nx: Int[32]", "@uleb128\nx: UInt[65]", "@uleb128\nx: Bytes",
        "@uleb128\n@little_endian\nx: UInt[32]", "@uleb128\n@uleb128\nx: UInt[16]",
        "a: UInt[4]\n@uleb128\nx: UInt[4]", "@uleb128\n@count(UInt[8])\nx: List[UInt[8]]",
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

    v6 = (struct.pack("!IHBB", 0x6abcdef0, 4, 253, 64)
          + bytes.fromhex("20010db8000000000000000000000001 20010db8000000000000000000000002") + b"test")
    sr = (struct.pack("!BBH6I", 0x81, 200, 12, 42, 1, 2, 3, 4, 5)
          + struct.pack("!IB", 7, 128) + (-2).to_bytes(3, "big", signed=True)
          + struct.pack("!4I", 9, 10, 11, 12))
    rr = struct.pack("!BBHI", 0x80, 201, 1, 43)
    modes(examples / "protocol/standards/paths_check.lsyn", v6 + sr + rr)

    (tmp / "control.lsyn").write_text('''module control
@derive(BinaryHeader)
public struct Counts:
    n: UInt[8]
    tag: UInt[3]
    flags: UInt[5]
    delta: Int[8]
''')
    prefix = '''from control import Counts as Sizes
@derive(BinaryHeader)
struct Meta:
    sizes: Sizes

@derive(BinaryHeader)
struct Frame:
'''
    case.write_text(prefix + '''    meta: Meta
    @length(meta.sizes.n)
    data: Bytes
    @count(meta.sizes.n)
    values: List[Int[24]]
    @when(meta.sizes.tag, 1)
    extra: Option[UInt[8]]

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val frame = Frame(Meta(Sizes(2, 1, 0, 0)), b"AB", [-8388608, 8388607], Some(7))
    val raw = encode_Frame(frame).value_or(b"")
    assert read_Frame(raw) == Some((frame, 12))
    stdout.write_bytes(raw)?
    return Ok(ExitStatus(0))
''')
    modes(case, bytes.fromhex("02 20 00 4142 800000 7fffff 07"))
    for fields in [
        "@length(meta.sizes.n)\nx: Bytes\nmeta: Meta",
        "meta: Meta\n@length(meta.sizes)\nx: Bytes",
        "meta: Meta\n@length(meta.sizes.n.x)\nx: Bytes",
        "meta: Meta\n@length(meta.bad.n)\nx: Bytes",
        "meta: Meta\n@count(meta.sizes.delta)\nx: List[Int[8]]",
        "meta: Meta\n@when(meta.sizes.tag, 8)\nx: Option[UInt[8]]",
        "n: UInt[8]\n@when(n, 1)\nmeta: Option[Meta]\n@length(meta.sizes.n)\nx: Bytes",
        "@count(UInt[8])\nmeta: List[Meta]\n@length(meta.sizes.n)\nx: Bytes",
    ]:
        case.write_text(prefix + "    " + fields.replace("\n", "\n    ") + "\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (fields, result.stderr)

    widths = [1, 64, 7, 3, 13, 6, 9, 1]
    values = [1, 0xfedcba9876543211, 127, 5, 0x1234, 63, 257, 0]
    bits = "".join(format(v, f"0{w}b") for v, w in zip(values, widths))
    case.write_text("@derive(BinaryHeader)\nstruct Packed:\n"
                    + "".join(f"    x{i}: UInt[{w}]\n" for i, w in enumerate(widths))
                    + f'''
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val p = Packed({", ".join(map(str, values))})
    val raw = encode_Packed(p).value_or(b"")
    assert read_Packed(raw) == Some((p, {len(bits)//8}))
    stdout.write_bytes(raw)?
    return Ok(ExitStatus(0))
''')
    modes(case, int(bits, 2).to_bytes(len(bits)//8, "big"))

    ip = struct.pack("!BBHHHBBHII4s", 0x46, 0, 36, 0x1234, 0x4000, 64, 17, 0,
                     0xc0000201, 0xc6336402, b"\x01\x01\x00\x00")
    total = sum(struct.unpack("!12H", ip))
    checksum = 65535 - ((total & 65535) + (total >> 16))
    udp = struct.pack("!HHHH", 12345, 9000, 12, 0) + b"test"
    modes(examples / "protocol/standards/lengths_check.lsyn",
          ip[:10] + struct.pack("!H", checksum) + ip[12:] + udp)
    h2 = struct.pack("!3sBBI", b"\x00\x00\x03", 0, 1, 0x7fffffff) + b"abc"
    frame = examples / "edge/http/http2/frame.lsyn"
    assert b"BinaryHeader Header (9 bytes)" in subprocess.check_output([cli, "prove", frame, "Header"])
    wire = subprocess.check_output([cli, "prove", frame, "Wire"])
    assert b"Wire (9 bytes + payload)" in wire and b"read budget and length mismatch" in wire
    assert b"arbitrary input bytes" in wire
    ipv6 = subprocess.check_output([cli, "prove", examples / "protocol/standards/ipv6.lsyn", "Packet"])
    assert b"Packet (40 bytes + payload)" in ipv6 and b"arbitrary input bytes" in ipv6
    assert b"PROVED" in subprocess.check_output(
        [cli, "prove", examples / "edge/http/http2/check.lsyn", "checked_frame"])
    modes(examples / "edge/http/http2/check.lsyn", h2 + struct.pack("!3sBBI", bytes(3), 4, 0, 0))

    case.write_text(r'''@derive(BinaryHeader)
struct Group:
    a: UInt[64]
    b: UInt[64]
    @count(a * 2 + b * 3)
    items: List[UInt[8]]

@derive(BinaryHeader)
struct Buffer:
    n: UInt[64]
    @length(n + 1)
    data: Bytes

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val group = Group(1, 1, [1, 2, 3, 4, 5])
    val raw = encode_Group(group).value_or(b"")
    assert scan_Group(raw) == Ok(Some((group, 21)))
    val top: UInt[64] = ~0
    val zeros = (0 as UInt[64]).to_be_bytes()
    assert scan_Group(top.to_be_bytes() + zeros) == Err(GroupReadError.TooLarge)
    assert scan_Group(zeros + top.to_be_bytes()) == Err(GroupReadError.TooLarge)
    assert scan_Group((top >> 1).to_be_bytes() + raw[8:16]) == Err(GroupReadError.TooLarge)
    assert encode_Group(Group(top, 0, [])) == None
    assert encode_Group(Group(0, top, [])) == None
    assert encode_Group(Group(top >> 1, 1, [])) == None
    assert encode_Buffer(Buffer(top, b"")) == None
    assert scan_Buffer(top.to_be_bytes()) == Err(BufferReadError.TooLarge)
    assert scan_Buffer(zeros + b"x") == Ok(Some((Buffer(0, b"x"), 9)))
    return Ok(ExitStatus(0))
''')
    modes(case)
    for expr in ["n * 0", "n * 18446744073709551616", "n + 18446744073709551616",
                 "n - later", "n + n * 0", "n + n + n", "n / 2", "n + n.bad"]:
        case.write_text(f"@derive(BinaryHeader)\nstruct Bad:\n    n: UInt[8]\n"
                        f"    @length({expr})\n    body: Bytes\n    later: UInt[8]\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (expr, result.stderr)

    entries = [(5, 65535), (0xfffe, 7), (5, 16385), (4, 0x7fffffff)]
    settings = struct.pack("!3sBBI", (6 * len(entries)).to_bytes(3, "big"), 4, 0, 0)
    settings += b"".join(struct.pack("!HI", *pair) for pair in entries)
    modes(examples / "edge/http/http2/settings_check.lsyn",
          settings + struct.pack("!3sBBI", bytes(3), 4, 1, 0))

    case.write_text(r'''@derive(BinaryHeader)
struct Label:
    @length(UInt[8])
    text: Text

@derive(BinaryHeader)
struct Table:
    @little_endian
    @length(UInt[16])
    labels: List[Label]
    marker: UInt[8]

@derive(BinaryHeader)
struct Words:
    size: UInt[64]
    @little_endian
    @length(size - 8)
    items: List[UInt[24]]

@derive(BinaryHeader)
struct Small:
    @length(UInt[8])
    values: List[UInt[16]]

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val table = Table([Label(""), Label("Я"), Label("a")], 255)
    val raw = encode_Table(table).value_or(b"")
    assert scan_Table(raw + raw, 9, 9) == Ok(Some((table, 18)))
    assert scan_Table(b"\x00\x00\xff") == Ok(Some((Table([], 255), 3)))
    for i in range(0 as UInt[64], 9 as UInt[64]):
        assert scan_Table(raw[:i]) == Ok(None)
        assert scan_Table(raw, max_bytes = i) == Err(TableReadError.TooLarge)
    assert scan_Table(b"\x01\x00\x01") == Err(TableReadError.InvalidSize)
    assert scan_Table(b"\x01\x00\x01ab" + raw) == Err(TableReadError.InvalidSize)
    assert scan_Table(b"xx\x02\x00\x01\xff!", 2) == Err(TableReadError.InvalidUtf8(5))
    val words = Words(14, [0xabcdef, 1])
    val encoded = encode_Words(words).value_or(b"")
    assert scan_Words(encoded) == Ok(Some((words, 14)))
    assert encode_Words(Words(11, [])) == None
    assert scan_Words(b"\xff\xff\xff\xff\xff\xff\xff\xff", max_bytes = 12) == Err(WordsReadError.TooLarge)
    assert scan_Small(b"\x03") == Err(SmallReadError.InvalidSize)
    assert scan_Small(b"\x02\xff") == Ok(None)
    var values: List[UInt[16]] = []
    for i in range(0 as UInt[16], 128 as UInt[16]):
        values.append(i)
    assert encode_Small(Small(values)) == None
    stdout.write_bytes(raw + encoded)?
    return Ok(ExitStatus(0))
''')
    modes(case, b"\x06\x00\x00\x02\xd0\xaf\x01a\xff" + struct.pack("!Q", 14)
          + bytes.fromhex("efcdab 010000"))

    modes(examples / "protocol/standards/mqtt_check.lsyn",
          bytes.fromhex("30 80 01 00 01 61 00") + b"x" * 124 + b"\xc0\x00")

    def uleb(value):
        out = bytearray()
        while value >= 128:
            value, digit = divmod(value, 128)
            out.append(digit + 128)
        return bytes(out + bytes([value]))

    values = [0, 1, 624485, 2**64 - 1]
    for shift in range(7, 64, 7):
        values.extend([2**shift - 1, 2**shift])
    case.write_text(r'''@derive(BinaryHeader)
struct Number:
    @uleb128
    value: UInt[64]

@derive(BinaryHeader)
struct Group:
    @uleb128
    n: UInt[8]
    @count(n)
    items: List[Number]
    @when(n, 2)
    @uleb128
    tag: Option[UInt[9]]

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val values: List[UInt[64]] = [VALUES]
    for number in values:
        val raw = encode_Number(Number(number)).value_or(b"")
        val end = raw.byte_length()
        assert scan_Number(raw + raw, end, end) == Ok(Some((Number(number), end + end)))
        for i in range(0 as UInt[64], end):
            assert scan_Number(raw[:i]) == Ok(None)
            assert scan_Number(raw, max_bytes = i) == Err(NumberReadError.TooLarge)
        stdout.write_bytes(raw)?
    val prefix = b"\xff\xff\xff\xff\xff\xff\xff\xff\xff"
    assert scan_Number(prefix) == Ok(None)
    assert scan_Number(prefix + b"\x02") == Err(NumberReadError.InvalidSize)
    assert scan_Number(prefix + b"\x80") == Err(NumberReadError.InvalidSize)
    assert scan_Number(prefix + b"\x00") == Err(NumberReadError.InvalidSize)
    assert scan_Number(b"\x81\x00") == Err(NumberReadError.InvalidSize)
    val group = Group(2, [Number(128), Number(0)], Some(511))
    val encoded = encode_Group(group).value_or(b"")
    assert scan_Group(encoded) == Ok(Some((group, 6)))
    assert scan_Group(b"\x00") == Ok(Some((Group(0, [], None), 1)))
    assert scan_Group(b"\x80\x02") == Err(GroupReadError.InvalidSize)
    assert scan_Group(b"\x02\x00\x01\x80\x04") == Err(GroupReadError.InvalidSize)
    assert encode_Group(Group(0, [], Some(1))) == None
    stdout.write_bytes(encoded)?
    return Ok(ExitStatus(0))
'''.replace("VALUES", ", ".join(map(str, values))))
    modes(case, b"".join(map(uleb, values)) + bytes.fromhex("02 8001 00 ff03"))

    # At every declared width the final group must reject the first
    # excess payload bit (or a continuation when all seven bits fit).
    declarations, checks = ["from std.reader import UlebLengthBuffer, UlebError\n"], []
    expected = bytearray()
    for width in range(1, 65):
        name = f"U{width}"
        declarations.append(f"@derive(BinaryHeader)\nstruct {name}:\n    @uleb128\n    n: UInt[{width}]\n")
        top = (1 << width) - 1
        raw = uleb(top)
        expected.extend(raw)
        invalid = "".join(f"\\x{x:02x}" for x in raw[:-1] + bytes([raw[-1] + 1]))
        checks.append(f'''    val top{width} = {name}({top})
    val raw{width} = encode_{name}(top{width}).value_or(b"")
    assert scan_{name}(raw{width}) == Ok(Some((top{width}, {len(raw)})))
    assert scan_{name}(b"{invalid}") == Err({name}ReadError.InvalidSize)
    var frames{width} = UlebLengthBuffer({width}, 0)
    assert frames{width}.push(b"{invalid}") == Err(UlebError.InvalidSize)
    assert frames{width}.push(raw{width}) == Err(UlebError.TooLong)
    assert frames{width}.is_empty()
    stdout.write_bytes(raw{width})?
''')
    case.write_text("".join(declarations) + "@entry\nfunction main() -> Result[ExitStatus, ConsoleError]:\n"
                    + "".join(checks) + "    return Ok(ExitStatus(0))\n")
    for mode in ("start", "start-jit"):
        assert subprocess.check_output([cli, mode, case]) == expected

    # DHCPv6 wire layout, independent of the generated enum mapping.
    dhcp = (bytes.fromhex("01 ab cd ef") + struct.pack("!HHH", 8, 2, 513)
            + struct.pack("!HH3sHH", 65000, 3, b"\x00\xffx", 14, 0))
    relay = bytes([12, 0]) + bytes(31) + b"\x01" + struct.pack("!HH", 9, len(dhcp))
    modes(examples / "protocol/standards/dhcpv6_check.lsyn", dhcp + relay + dhcp)

    switch = r'''@derive(BinaryHeader)
struct Meta:
    kind: UInt[8]
    size: UInt[8]

enum Value:
    Number(x: Int[24])
    Raw(data: Bytes)

@derive(BinaryHeader)
struct Item:
    header: Meta
    @switch(header.kind, 1: Number, _: Raw)
    @little_endian
    @length(header.size)
    data: Value

@derive(BinaryHeader)
struct Table:
    @length(UInt[8])
    items: List[Item]
'''
    case.write_text(switch + r'''
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val first = Item(Meta(1, 3), Value.Number(-2))
    val other = Item(Meta(3, 0), Value.Raw(b""))
    val table = Table([first, other])
    val raw = encode_Table(table).value_or(b"")
    assert scan_Table(raw) == Ok(Some((table, 8)))
    assert scan_Table(b"\x04\x01\x03\xfe\xff\xff") == Err(TableReadError.InvalidSize)
    assert encode_Item(Item(Meta(1, 4), Value.Number(0))) == None
    assert encode_Item(Item(Meta(1, 3), Value.Raw(b"abc"))) == None
    stdout.write_bytes(raw)?
    return Ok(ExitStatus(0))
''')
    modes(case, bytes.fromhex("07 0103 feffff 0300"))
    for bad in [
        switch.replace("1: Number", "256: Number"),
        switch.replace("1: Number", "1: Number, 1: Raw"),
        switch.replace("1: Number", "1: Number, 2: Number"),
        switch.replace("1: Number", "1: Missing"),
        switch.replace(", _: Raw", ""),
        switch.replace("header.kind", "header.bad"),
        switch.replace("data: Bytes", "data: UInt[8]"),
        switch.replace("x: Int[24]", "x: UInt[3]"),
        switch.replace("    @length(header.size)\n", ""),
        switch.replace("    Number(", "    Extra\n    Number("),
        switch.replace("data: Value", "data: Meta"),
    ]:
        case.write_text(bad)
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (bad, result.stderr)

    def h2_frame(kind, flags, stream, payload):
        return struct.pack("!3sBBI", len(payload).to_bytes(3, "big"), kind, flags, stream) + payload

    opaque = bytes.fromhex("ff00010203040506")
    modes(examples / "edge/http/http2/control_check.lsyn",
          h2_frame(8, 0, 3, struct.pack("!I", 0x7fffffff)) +
          h2_frame(6, 0, 0, opaque) + h2_frame(6, 1, 0, opaque) +
          h2_frame(3, 0, 3, struct.pack("!I", 8)) +
          h2_frame(7, 0, 0, struct.pack("!II", 3, 2) + b"x\x00\xff"))

    (tmp / "labels.lsyn").write_text(r'''module labels
@derive(BinaryHeader)
@magic(b"L")
public struct Label:
    @length(UInt[8])
    text: Text
''')
    nested = '''from labels import Label as Name
enum Value:
    Known(item: Name)
    Other(data: Bytes)

@derive(BinaryHeader)
struct Envelope:
    kind: UInt[8]
    @switch(kind, 1: Known, _: Other)
    @length(UInt[8])
    data: Value

@derive(BinaryHeader)
struct Outer:
    @length(UInt[16])
    inner: Envelope
    marker: UInt[8]
'''
    case.write_text(nested + r'''
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val entry = Envelope(1, Value.Known(Name("ab")))
    val packet = Outer(entry, 255)
    val raw = encode_Outer(packet).value_or(b"")
    assert scan_Outer(raw + raw, 9, 9) == Ok(Some((packet, 18)))
    for i in range(0 as UInt[64], 9 as UInt[64]):
        assert scan_Outer(raw[:i]) == Ok(None)
        assert scan_Outer(raw, max_bytes = i) == Err(OuterReadError.TooLarge)
    assert scan_Outer(b"\x00\x05" + raw[2:]) == Err(OuterReadError.InvalidSize)
    assert scan_Outer(b"\x00\x07" + raw[2:] + b"x") == Err(OuterReadError.InvalidSize)
    assert scan_Envelope(b"\x01\x03L\x02ab") == Err(EnvelopeReadError.InvalidSize)
    assert scan_Envelope(b"\x01\x05L\x02abx") == Err(EnvelopeReadError.InvalidSize)
    assert scan_Envelope(b"\x01\x04L\x02a") == Ok(None)
    assert scan_Envelope(b"\x01\x00") == Err(EnvelopeReadError.InvalidSize)
    assert scan_Outer(raw[:4] + b"X" + raw[5:]) == Err(OuterReadError.BadMagic)
    assert scan_Outer(raw + raw[:7] + b"\xff" + raw[8:], 9) == Err(OuterReadError.InvalidUtf8(16))
    stdout.write_bytes(raw)?
    return Ok(ExitStatus(0))
''')
    modes(case, b"\x00\x06\x01\x04L\x02ab\xff")
    for decl in ["struct Plain:\n    x: UInt[8]", "enum Plain:\n    X"]:
        case.write_text(decl + "\n" + nested[nested.index("enum Value:"):].replace("item: Name", "item: Plain"))
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, result.stderr

    (tmp / "taildata.lsyn").write_text('''module taildata
@derive(BinaryHeader)
public struct Note:
    @rest
    text: Text
''')
    case.write_text(r'''from taildata import Note
@derive(BinaryHeader)
struct Envelope:
    @length(UInt[8])
    note: Note
    marker: UInt[8]

@derive(BinaryHeader)
struct Numbers:
    id: UInt[8]
    @little_endian
    @rest
    values: List[UInt[16]]

@derive(BinaryHeader)
struct Blob:
    @rest
    data: Bytes

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val packet = Envelope(Note("Я"), 7)
    val raw = encode_Envelope(packet).value_or(b"")
    assert scan_Envelope(raw + raw, 4, 4) == Ok(Some((packet, 8)))
    assert scan_Envelope(b"\x00\x07") == Ok(Some((Envelope(Note(""), 7), 2)))
    assert scan_Envelope(raw + b"\x02x\xff\x07", 4) == Err(EnvelopeReadError.InvalidUtf8(6))
    assert scan_Blob(raw, 4, 0) == Ok(Some((Blob(b""), 4)))
    assert scan_Blob(raw, 5, 0) == Err(BlobReadError.InvalidStart)
    assert scan_Blob(raw, 1, ~0) == Err(BlobReadError.TooLarge)
    assert scan_Blob(raw, 1, 4) == Ok(None)
    assert scan_Blob(raw, 1, 4, max_bytes = 3) == Err(BlobReadError.TooLarge)
    assert scan_Blob(raw, 1, 2, max_bytes = 3) == Ok(Some((Blob(raw[1:3]), 3)))
    val numbers = Numbers(7, [258, 65535])
    val encoded = encode_Numbers(numbers).value_or(b"")
    assert read_Numbers(encoded) == Some((numbers, 5))
    assert scan_Numbers(encoded + raw, 0, 5) == Ok(Some((numbers, 5)))
    assert scan_Numbers(encoded, 0, 4) == Err(NumbersReadError.InvalidSize)
    assert scan_Numbers(encoded, 0, 1) == Ok(Some((Numbers(7, []), 1)))
    stdout.write_bytes(raw + encoded)?
    return Ok(ExitStatus(0))
''')
    modes(case, b"\x02\xd0\xaf\x07" + struct.pack("<BHH", 7, 258, 65535))
    for fields in [
        "@rest\nx: UInt[8]", "@rest\nx: Bytes\ny: UInt[8]", "@rest\n@rest\nx: Bytes",
        "@rest\n@count(UInt[8])\nx: List[UInt[8]]", "@rest\n@length(UInt[8])\nx: Bytes",
        "x: Note", "@count(UInt[8])\nx: List[Note]", "@length(UInt[8])\nx: List[Note]",
        "@rest\nx: List[Note]", "n: UInt[8]\n@when(n, 1)\nx: Option[Note]",
    ]:
        case.write_text("from taildata import Note\n@derive(BinaryHeader)\nstruct Bad:\n    "
                        + fields.replace("\n", "\n    ") + "\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (fields, result.stderr)

    first = struct.pack("!BIB", 2, 0x80000001, 31) + b"\x82\x00\x00"
    modes(examples / "edge/http/http2/fragments_check.lsyn",
          h2_frame(1, 0x29, 3, first) + h2_frame(9, 0, 3, b"") +
          h2_frame(9, 0x2c, 3, b"\x86\x84") + h2_frame(0, 0x29, 3, b"\x00abc"))

    flags = '''@derive(BinaryHeader)
struct Bits:
    flags: UInt[3]
    rest: UInt[5]

@derive(BinaryHeader)
struct Packet:
    header: Bits
    @when(header.flags & 5, 1)
    first: Option[UInt[8]]
    @when(header.flags & 2, 0)
    second: Option[UInt[8]]
'''
    case.write_text(flags + r'''
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    for i in range(0 as UInt[8], 8 as UInt[8]):
        val bits = Bits(i.try_as::[UInt[3]]().ok().value_or(0), 0)
        val a: Option[UInt[8]] = if i == 1 or i == 3:
            Some(11)
        else:
            None
        val b: Option[UInt[8]] = if i == 0 or i == 1 or i == 4 or i == 5:
            Some(22)
        else:
            None
        val packet = Packet(bits, a, b)
        val raw = encode_Packet(packet).value_or(b"")
        assert scan_Packet(raw) == Ok(Some((packet, raw.byte_length())))
        stdout.write_bytes(raw)?
    return Ok(ExitStatus(0))
''')
    modes(case, b"".join(bytes([i << 5]) + (b"\x0b" if i & 5 == 1 else b"") +
                         (b"\x16" if not i & 2 else b"") for i in range(8)))
    for expr in ["0, 0", "8, 0", "5, 2", "18446744073709551616, 0"]:
        case.write_text(flags.replace("5, 1", expr))
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (expr, result.stderr)

    modes(examples / "edge/http/http2/hpack_check.lsyn",
          b"\x3f\x9a\x0a\x40\x0acustom-key\x0dcustom-header\x04\x0c/sample/path"
          b"\x10\x08password\x06secret\x82")

    def prefix_integer(value, width):
        maximum = (1 << width) - 1
        flags = 255 ^ maximum
        if value < maximum:
            return bytes([flags | value])
        return b"\xff" + uleb(value - maximum)

    declarations, checks = [], []
    expected = bytearray()
    for width in range(1, 9):
        name = f"Prefix{width}"
        flags = f"    flags: UInt[{8-width}]\n" if width < 8 else ""
        args = f"{(1 << (8-width))-1}, " if width < 8 else ""
        declarations.append(f"@derive(BinaryHeader)\nstruct {name}:\n{flags}    @prefix_int\n    n: UInt[64]\n")
        maximum = (1 << width) - 1
        values = [0, maximum - 1, maximum, maximum + 127, maximum + 128, 1337, 2**64 - 1]
        expected.extend(b"".join(prefix_integer(value, width) for value in values))
        checks.append(f'''    val numbers{width}: List[UInt[64]] = [{", ".join(map(str, values))}]
    for n in numbers{width}:
        val item = {name}({args}n)
        val raw = encode_{name}(item).value_or(b"")
        val end = raw.byte_length()
        assert scan_{name}(raw + raw, end, end) == Ok(Some((item, end + end)))
        for i in range(0 as UInt[64], end):
            assert scan_{name}(raw[:i]) == Ok(None)
            assert scan_{name}(raw, max_bytes = i) == Err({name}ReadError.TooLarge)
        stdout.write_bytes(raw)?
''')
    case.write_text("".join(declarations) + r'''
@derive(BinaryHeader)
struct Tiny:
    tag: UInt[3]
    @prefix_int
    n: UInt[8]

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    assert scan_Tiny(b"\x1f\xe0\x01") == Ok(Some((Tiny(0, 255), 3)))
    assert scan_Tiny(b"\x1f\xe1\x01") == Err(TinyReadError.InvalidSize)
    assert scan_Tiny(b"\x1f\x80\x80") == Err(TinyReadError.InvalidSize)
    assert scan_Prefix5(b"\x1f\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01") == Err(Prefix5ReadError.InvalidSize)
''' + "".join(checks) + "    return Ok(ExitStatus(0))\n")
    modes(case, expected)
    for fields in ["x: Int[32]", "x: UInt[7]", "@little_endian\nx: UInt[32]",
                   "@uleb128\nx: UInt[64]", "@prefix_int\nx: UInt[8]", "x: UInt[65]"]:
        case.write_text("@derive(BinaryHeader)\nstruct Bad:\n    @prefix_int\n    "
                        + fields.replace("\n", "\n    ") + "\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (fields, result.stderr)

    modes(examples / "edge/http/http2/hpack_decode_check.lsyn", bytes(range(256)))

    modes(examples / "edge/http/http2/response_check.lsyn",
          h2_frame(1, 4, 1, b"\x88") + h2_frame(0, 0, 1, b"abcde") +
          h2_frame(1, 4, 3, b"\x88") + h2_frame(0, 0, 3, b"12") +
          h2_frame(0, 1, 1, b"f") + h2_frame(0, 1, 3, b"3"))

    # Independent reference bytes for two extensions sharing one byte.
    def option_part(n):
        if n < 13:
            return n, b""
        if n < 269:
            return 13, bytes([n - 13])
        return 14, (n - 269).to_bytes(2, "big")

    values = [0, 12, 13, 14, 268, 269, 270, 65804]
    expected = bytearray()
    for delta in values:
        for size in values:
            a, da = option_part(delta)
            b, db = option_part(size)
            expected.extend(bytes([a * 16 + b]) + da + db)
    case.write_text(r'''
@derive(BinaryHeader)
struct Prefix:
    @extended(4, 13, UInt[8], UInt[16], offset)
    delta: UInt[32]
    @extended(4, 13, UInt[8], UInt[16], offset)
    size: UInt[32]

@derive(BinaryHeader)
struct Mixed:
    @extended(4, 13, UInt[8], UInt[16], offset)
    n: UInt[32]
    flags: UInt[4]
    @length(n)
    data: Bytes

@derive(BinaryHeader)
struct Absolute:
    @extended(8, 126, UInt[16], UInt[64])
    n: UInt[64]

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val values: List[UInt[32]] = [0, 12, 13, 14, 268, 269, 270, 65804]
    for a in values:
        for b in values:
            val item = Prefix(a, b)
            val raw = encode_Prefix(item).value_or(b"")
            val end = raw.byte_length()
            assert scan_Prefix(raw + raw, end, end) == Ok(Some((item, end + end)))
            for i in range(0 as UInt[64], end):
                assert scan_Prefix(raw[:i]) == Ok(None)
                assert scan_Prefix(raw, max_bytes = i) == Err(PrefixReadError.TooLarge)
            stdout.write_bytes(raw)?
    assert scan_Prefix(b"\xf0") == Err(PrefixReadError.InvalidSize)
    assert scan_Prefix(b"\x0f") == Err(PrefixReadError.InvalidSize)
    assert encode_Prefix(Prefix(65805, 0)).is_none()
    val mixed = Mixed(13, 10, b"0123456789abc")
    val data = b"\xda\x000123456789abc"
    assert encode_Mixed(mixed) == Some(data)
    assert read_Mixed(data) == Some((mixed, 15))
    assert encode_Mixed(Mixed(13, 10, b"")).is_none()
    assert scan_Mixed(data, max_bytes = 14) == Err(MixedReadError.TooLarge)
    assert scan_Absolute(b"\x7e\x00\x7d") == Err(AbsoluteReadError.InvalidSize)
    assert scan_Absolute(b"\x7f\x00\x00\x00\x00\x00\x00\xff\xff") == Err(AbsoluteReadError.InvalidSize)
    assert scan_Absolute(b"\x80") == Err(AbsoluteReadError.InvalidSize)
    assert encode_Absolute(Absolute(~0)) == Some(b"\x7f\xff\xff\xff\xff\xff\xff\xff\xff")
    return Ok(ExitStatus(0))
''')
    modes(case, expected)

    attr = "@extended(4, 13, UInt[8], UInt[16], offset)"
    for bad in [attr.replace("13", "15"), attr.replace("4,", "9,"),
                attr.replace("16", "8"), attr.replace("16", "64"),
                attr.replace("UInt[8]", "Int[8]"), attr + "\n" + attr,
                "@little_endian\n" + attr, "@uleb128\n" + attr,
                "@prefix_int\n" + attr, "flag: UInt[5]\n" + attr]:
        case.write_text("@derive(BinaryHeader)\nstruct Bad:\n    " +
                        bad.replace("\n", "\n    ") + "\n    n: UInt[32]\n    pad: UInt[4]\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (bad, result.stderr)

    case.write_text(r'''
@derive(BinaryHeader)
struct Field:
    @length(UInt[8])
    data: Bytes

@derive(BinaryHeader)
struct Body:
    @until(0xff)
    fields: List[Field]
    @rest
    payload: Bytes

@derive(BinaryHeader)
struct Envelope:
    @length(UInt[8])
    body: Body
    tail: UInt[8]

@derive(BinaryHeader)
struct Words:
    @until(0)
    entries: List[UInt[16]]
    @rest
    text: Text

@entry
function main() -> ExitStatus:
    assert read_Body(b"") == Some((Body([], b""), 0))
    assert encode_Body(Body([], b"")) == Some(b"")
    assert read_Body(b"\xff\xff") == Some((Body([], b"\xff"), 2))
    val body = Body([Field(b"\xff"), Field(b"")], b"\xffx")
    val raw = b"\x01\xff\x00\xff\xffx"
    assert encode_Body(body) == Some(raw)
    assert read_Body(raw) == Some((body, 6))
    assert read_Body(raw[:3]) == Some((Body(body.fields, b""), 3))
    assert scan_Body(raw, 0, 4) == Err(BodyReadError.InvalidSize)
    assert scan_Body(raw, 0, 1) == Err(BodyReadError.InvalidSize)
    assert scan_Body(raw, 0, 7) == Ok(None)
    assert scan_Body(raw, 0, 6, 5) == Err(BodyReadError.TooLarge)
    assert read_Envelope(b"\x06" + raw + b"\x07") == Some((Envelope(body, 7), 8))
    assert scan_Envelope(b"\x01\xffx") == Err(EnvelopeReadError.InvalidSize)
    assert encode_Words(Words([1], "")).is_none()
    assert encode_Words(Words([256], "a")) == Some(b"\x01\x00\x00a")
    assert read_Words(b"\x01\x00\x00a") == Some((Words([256], "a"), 4))
    assert scan_Words(b"\x01x", 0, 1) == Err(WordsReadError.InvalidSize)
    assert scan_Words(b"x\x00\xff", 1, 2) == Err(WordsReadError.InvalidUtf8(2))
    return ExitStatus(0)
''')
    modes(case)
    for fields in ["@until(256)\nx: List[UInt[8]]", "@until(1)\nx: Bytes",
                   "@until(0)\n@until(1)\nx: List[UInt[8]]",
                   "@until(1)\n@count(UInt[8])\nx: List[UInt[8]]",
                   "@until(1)\nx: List[UInt[8]]\ny: UInt[8]"]:
        case.write_text("@derive(BinaryHeader)\nstruct Bad:\n    "
                        + fields.replace("\n", "\n    ") + "\n    @rest\n    payload: Bytes\n")
        result = subprocess.run([cli, "check", case], capture_output=True)
        assert result.returncode and b"E_DERIVE" in result.stderr, (fields, result.stderr)
