"""Check the stronger arbitrary-input contract and nested signature failures."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
examples = Path(__file__).resolve().parents[2] / "examples"
for source, names in {
    "edge/http/http2/control": "Window GoAway Packet",
    "edge/http/http2/fragments": "Priority DataWire HeadersWire",
    "edge/http/http2/frame": "Header Wire",
    "edge/http/http2/hpack": "Indexed Resize Literal Incremental Plain",
    "edge/http/http2/settings": "Setting Wire",
    "edge/http/websocket/wire": "Header",
    "edge/http/websocket/check": "Packet",
    "edge/http/websocket/registry_check": "Tag",
    "protocol/batch": "Reading Station Batch",
    "protocol/standards/mqtt": "Header Packet",
    "protocol/native": "Telemetry",
    "protocol/header_bench": "Record",
    "protocol/header_nested": "Item Meta Envelope",
    "protocol/read_frames": "Packet",
    "protocol/standards/arp": "Packet",
    "protocol/standards/dhcpv6": "Header RelayHeader DhcpOption Options Message",
    "protocol/standards/dns": "Header LabelHead QuestionFields RecordHeader SoaTimes",
    "protocol/standards/ethernet": "Tag Header",
    "protocol/standards/ipv4": "Header Packet",
    "protocol/standards/ipv6": "Header Packet",
    "protocol/standards/ntp": "Timestamp Header",
    "protocol/standards/rtcp": "Common Sender Reception Report",
    "protocol/standards/socks": "Greeting Selection",
    "protocol/standards/rtp": "Extension Header",
    "protocol/standards/udp": "Header Datagram",
}.items():
    for name in names.split():
        result = subprocess.check_output([cli, "prove", examples / (source + ".lsyn"), name])
        if (source, name) in {("protocol/standards/ipv4", "Header"), ("protocol/standards/udp", "Header"),
                             ("edge/http/http2/frame", "Header"), ("protocol/header_bench", "Record"),
                             ("protocol/read_frames", "Packet")}:
            assert b"frame boundary, body budget" in result, result
        if source.endswith("/rtp") and name == "Header":
            assert b"independent list offsets, conditional presence" in result, result
            assert b"count overflow, count mismatch" in result, result
        if name == "Envelope":
            assert b"6 bytes + payload + bounded record list + optional record" in result, result
            assert b"shared count, record signatures, record length overflow" in result, result
            assert b"arbitrary start and read budget, frame boundary, body budget" in result, result
        if name == "Batch":
            assert b"8 bytes + payload + 2 counted lists" in result, result
            assert b"independent list offsets, UTF-8 error offset" in result, result
        if name == "Report":
            assert b"8 or 28 bytes + counted record list" in result, result
            assert b"count mismatch, conditional presence" in result, result
        if name in ("Options", "Message"):
            prefix = b"0" if name == "Options" else b"4"
            assert prefix + b" prefix bytes + tagged record list" in result, result
            assert b"exact window, strict progress, ordered round trip" in result, result
        if name == "DhcpOption" or (source.endswith("/control") and name == "Packet"):
            assert b"variant selection, length checks, unknown tag preservation" in result, result
            assert b"arbitrary start and read budget" in result, result
            if name == "Packet":
                assert b"nested record boundaries" in result, result
        if source.endswith("/hpack"):
            assert b"prefix integer, overflow rejection" in result and b"or 11 bytes" in result, result
            assert b"arbitrary start and read budget" in result, result
            if name in ("Incremental", "Plain"):
                assert b"child byte order, conditional presence, error propagation" in result, result
            if name == "Literal":
                assert b"length mismatch" in result and b"payload truncation" in result, result
        if source.endswith("/mqtt"):
            assert b"2, 3, 4 or 5 bytes" in result and b"canonical ULEB128, overflow rejection" in result, result
            if name == "Packet":
                assert b"length mismatch" in result, result
        if name in ("Station", "Telemetry"):
            assert b"UTF-8 error offset" in result, result
        if source.endswith("/ipv4"):
            assert b"length underflow" in result, result
            if name == "Packet":
                assert b"20 bytes + 2 payloads" in result, result
        if source.endswith("/settings") and name == "Wire":
            assert b"9 bytes + record list" in result and b"record alignment" in result, result
        if name in ("GoAway", "DataWire", "HeadersWire"):
            assert b"explicit window" in result and b"incomplete input" in result, result
            if name == "HeadersWire":
                assert b"9, 10, 14 or 15 bytes + rest" in result, result
        if name in ("Greeting", "Extension"):
            assert b"counted list" in result and b"count overflow" in result, result
        assert b"arbitrary input bytes" in result, (source, name, result)

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "nested.lsyn"
    app = Path(work) / "nested"
    src.write_text(r'''@derive(BinaryHeader)
@magic(b"XY")
struct Inner:
    size: UInt[8]

@derive(BinaryHeader)
@magic(b"AB")
struct Outer:
    tag: UInt[8]
    head: Inner
    @length(head.size)
    data: Bytes

@entry
function main():
    val raw = b"AB!XY\x02hi"
    for cut in range(0 as UInt[64], 8 as UInt[64]):
        assert scan_Outer(raw[:cut]) == Ok(None)
    assert scan_Outer(raw + b"!") == Ok(Some((Outer(33, Inner(2), b"hi"), 8)))
    for i in range(0 as UInt[64], 256 as UInt[64]):
        val byte = i.try_as::[UInt[8]]().ok().value_or(0).to_be_bytes()
        if i != 65:
            assert scan_Outer(byte) == Err(OuterReadError.BadMagic)
        if i != 66:
            assert scan_Outer(b"A" + byte + raw[2:]) == Err(OuterReadError.BadMagic)
        if i != 88:
            assert scan_Outer(raw[:3] + byte) == Err(OuterReadError.BadMagic)
        if i != 89:
            assert scan_Outer(raw[:4] + byte + raw[5:]) == Err(OuterReadError.BadMagic)
''')
    assert b"arbitrary input bytes" in subprocess.check_output([cli, "prove", src, "Outer"])
    (Path(work) / "arp.lsyn").write_bytes((examples / "protocol/standards/arp.lsyn").read_bytes())
    addresses = Path(work) / "addresses.lsyn"
    addresses.write_bytes((Path(__file__).parent / "fixtures/header_arp.lsyn").read_bytes())
    conditional = Path(__file__).parent / "fixtures/header_when.lsyn"
    proof = subprocess.check_output([cli, "prove", conditional, "Record"])
    assert b"2 or 4 bytes + payload" in proof and b"conditional presence and arbitrary input bytes" in proof
    (Path(work) / "wire.lsyn").write_bytes((examples / "edge/http/websocket/wire.lsyn").read_bytes())
    extended = Path(work) / "extended.lsyn"
    extended.write_bytes((Path(__file__).parent / "fixtures/header_extended.lsyn").read_bytes())
    # CoAP imports ws from Edge's assembled module directory.
    modules = Path(work) / "coap"
    modules.mkdir()
    for file in [*(examples / "edge/http/websocket").glob("*.lsyn"), examples / "edge/src/coap.lsyn"]:
        (modules / file.name).write_bytes(file.read_bytes())
    coap = modules / "coap.lsyn"
    proof = subprocess.check_output([cli, "prove", coap, "Field"])
    assert b"1, 2, 3, 4 or 5 bytes + payload" in proof and b"canonical extensions, arbitrary start and read budget and arbitrary input bytes" in proof
    proof = subprocess.check_output([cli, "prove", coap, "Packet"])
    assert b"boundary marker, payload suffix, exact window, strict progress, ordered round trip" in proof
    coap.write_bytes(coap.read_bytes() + (Path(__file__).parent / "fixtures/header_coap.lsyn").read_bytes())
    counted = Path(work) / "counted.lsyn"
    counted.write_bytes((Path(__file__).parent / "fixtures/header_counted.lsyn").read_bytes())
    for name, detail in [("Counter", b"count overflow"), ("Direct", b"count mismatch")]:
        proof = subprocess.check_output([cli, "prove", counted, name])
        assert detail in proof and b"arbitrary input bytes" in proof, proof
    # Exercise private wire records against independent bytes for all 256 flag values.
    http2 = examples / "edge/http/http2"
    fragments = Path(work) / "fragments.lsyn"
    fragments.with_name("frame.lsyn").write_bytes((http2 / "frame.lsyn").read_bytes())
    fragments.write_bytes((http2 / "fragments.lsyn").read_bytes()
                          + (Path(__file__).parent / "fixtures/header_rest.lsyn").read_bytes())
    settings = Path(work) / "settings.lsyn"
    settings.write_bytes((http2 / "settings.lsyn").read_bytes()
                         + (Path(__file__).parent / "fixtures/header_settings.lsyn").read_bytes())
    for module in ("ntp.lsyn", "rtcp.lsyn", "ipv4.lsyn", "ethernet.lsyn", "mqtt.lsyn"):
        (Path(work) / module).write_bytes((examples / "protocol/standards" / module).read_bytes())
    # The imported alias and an unrelated local Timestamp have different layouts.
    alias = Path(work) / "alias.lsyn"
    alias.write_text("""from ntp import Timestamp as Time

@derive(BinaryHeader)
struct Timestamp:
    local: UInt[8]

@derive(BinaryHeader)
struct Wire:
    first: Time
    other: Timestamp
    last: Time
""")
    proof = subprocess.check_output([cli, "prove", alias, "Wire"])
    assert b"17 bytes" in proof and b"arbitrary input bytes" in proof, proof
    clocks = Path(work) / "clocks.lsyn"
    clocks.write_bytes((Path(__file__).parent / "fixtures/header_clocks.lsyn").read_bytes())
    ip = Path(work) / "ip.lsyn"
    ip.write_bytes((Path(__file__).parent / "fixtures/header_ipv4.lsyn").read_bytes())
    mac = Path(work) / "mac.lsyn"
    mac.write_bytes((Path(__file__).parent / "fixtures/header_ethernet.lsyn").read_bytes())
    for case in (src, addresses, conditional, extended, coap, counted, fragments, settings, clocks, ip, mac):
        subprocess.run([cli, "build", "-O2", case, app], check=True)
        for command in ([cli, "start", case], [cli, "start-jit", case], [app]):
            subprocess.run(command, check=True)

    # Python's strict decoder gives the start of the first invalid sequence.
    # Four bytes precede the string, including the offset of the entire record.
    def status(body):
        try:
            body.decode("utf-8", "strict")
            return 0
        except UnicodeDecodeError as error:
            return 4 + error.start

    samples = [b"", b"\0", b"\xc2", b"\x80", b"\xff", b"\xc0\x80", b"\xe0\x80\x80",
               b"\xed\xa0\x80", b"\xf0\x80\x80\x80", b"\xf4\x90\x80\x80", b"\xf5\x80\x80\x80"]
    for scalar in (0x80, 0x7ff, 0x800, 0xd7ff, 0xe000, 0xffff, 0x10000, 0x10ffff):
        encoded = chr(scalar).encode()
        samples.extend(encoded[:i] for i in range(1, len(encoded) + 1))
        samples.extend(encoded[:i] + b"!" + encoded[i + 1:] for i in range(1, len(encoded)))
    samples += ["é".encode() + body for body in samples]
    literals = ", ".join('b"' + ''.join(f'\\x{b:02x}' for b in body) + '"' for body in samples)
    station = (examples / "protocol/batch.lsyn").read_text().split("@derive(BinaryHeader)", 2)
    driver = (Path(__file__).parent / "fixtures/header_utf8.lsyn").read_text()
    oracle = Path(work) / "oracle.lsyn"
    oracle.write_text("@derive(BinaryHeader)" + station[1] + driver.replace("SAMPLES", literals))
    expected = bytes(map(status, samples))
    expected += bytes(status(i.to_bytes(2, "big")) for i in range(65536))
    subprocess.run([cli, "build", "-O2", oracle, app], check=True)
    assert subprocess.check_output([app]) == expected
    oracle.write_text(oracle.read_text().replace("65536 as UInt", "0 as UInt"))
    for mode in ("start", "start-jit"):
        assert subprocess.check_output([cli, mode, oracle]) == expected[:len(samples)]

    # Python integers have no machine overflow. Check prefix addition
    # separately from the end of the literal (cursor + declared length).
    def hpack_result(raw):
        value = raw[0] % 128
        used = 1
        if value == 127:
            for i, byte in enumerate(raw[1:]):
                value += (byte % 128) * 128**i
                used += 1
                if value >= 2**64 or (i == 9 and byte >= 128):
                    return b"\xff\xff"
                if byte < 128:
                    break
            else:
                return b"\0\0"
        end = used + value
        status = 254 if end >= 2**64 else end if end <= len(raw) else 0
        return bytes([used, raw[0] // 128]) + value.to_bytes(8, "big") + bytes([status])

    hpack = Path(work) / "hpack.lsyn"
    hpack.write_bytes((http2 / "hpack.lsyn").read_bytes()
                      + (Path(__file__).parent / "fixtures/header_hpack.lsyn").read_bytes())
    subprocess.run([cli, "build", "-O2", hpack, app], check=True)
    expected = bytearray()
    for i in range(65536):
        pair = i.to_bytes(2, "big")
        expected.extend(hpack_result(pair))
        expected.extend(hpack_result(b"\xff" + pair[:1] + b"\xff" * 8 + pair[1:]))
    assert subprocess.check_output([app]) == expected
    hpack.write_text(hpack.read_text().replace("65536 as UInt[32]", "0 as UInt[32]"))
    for mode in ("start", "start-jit"):
        subprocess.run([cli, mode, hpack], check=True)

    # Decode the parent records independently, including failure precedence.
    def fields(raw, start, budget, width):
        if start > len(raw):
            return b"X"
        cursor = start

        def take(size):
            nonlocal cursor
            if size > budget - (cursor - start) or cursor + size >= 2**64:
                raise ValueError(b"L")
            if size > len(raw) - cursor:
                raise ValueError(b"?")
            cursor += size
            return raw[cursor-size:cursor]

        def number(bits):
            first = take(1)[0]
            maximum = (1 << bits) - 1
            value = first & maximum
            if value == maximum:
                for shift in range(0, 64, 7):
                    digit = take(1)[0]
                    value += (digit & 127) << shift
                    if value >= 2**64 or (shift == 63 and digit > 1):
                        raise ValueError(b"!")
                    if digit < 128:
                        break
            return bytes([first >> bits]), value

        def literal():
            flag, size = number(7)
            return flag + size.to_bytes(8, "big") + take(size)

        try:
            tag, index = number(width)
            key = b"I" if index else b"N" + literal()
            body = literal()
            return b"S" + tag + index.to_bytes(8, "big") + cursor.to_bytes(8, "big") + key + body
        except ValueError as error:
            return error.args[0]

    fixtures = Path(__file__).parent / "fixtures"
    nested = (fixtures / "header_hpack_nested.lsyn").read_text()
    original = (http2 / "hpack.lsyn").read_text()
    for record, width in (("Incremental", 6), ("Plain", 4)):
        contracts = (fixtures / "header_hpack_contract.lsyn").read_text()
        contracts = contracts.replace("Incremental", record).replace("UInt[2]", f"UInt[{8-width}]")
        contracts = contracts.replace("index < 63", f"index < {(1 << width)-1}")
        hpack.write_text(original + contracts)
        for goal in ("inline_pair", "indexed_pair"):
            assert b"PROVED:" in subprocess.check_output([cli, "prove", hpack, goal])
        zero = bytes([1 << width])
        indexed = bytes([(1 << width) + 1])
        saturated = bytes([(2 << width) - 1])
        huge = b"\xff" * 10 + b"\x01"
        edge = b"\xff\xf5\xfe" + b"\xff" * 7 + b"\x01"
        long_field = b"\xff\x01" + bytes(range(128))
        samples = [zero + b"\0\0!", zero + b"\x82ab\x03xyz!", indexed + b"\x82ab!",
                   saturated + b"\0\x01x", saturated + b"\x80\0\0", saturated + huge,
                   zero + huge, zero + b"\x01k" + huge, indexed + edge, zero + edge,
                   zero + b"\0" + edge, zero + long_field + b"\x01!", indexed + long_field,
                   zero + b"\x01k" + long_field, zero + b"\x7f\x80\0" + b"x"*127 + b"\0"]
        literals = ", ".join('b"' + ''.join(f'\\x{b:02x}' for b in wire) + '"' for wire in samples)
        driver = r'''
@entry
function main() -> Result[ExitStatus, ConsoleError]:
    for sample in [SAMPLES]:
        for cut in range(0 as UInt[64], sample.byte_length() + 1):
            val input = b"abc" + sample[:cut]
            for limit in [0 as UInt[64], 1, 2, 3, 4, 5, 10, 11, 12, 13, cut, cut + 1, ~0]:
                stdout.write_bytes(observe(input, 3, limit))?
    stdout.write_bytes(observe(b"", 1, 0))?
    return Ok(ExitStatus(0))
'''
        hpack.write_text(original + nested.replace("Incremental", record) + driver.replace("SAMPLES", literals))
        expected = bytearray()
        for wire in samples:
            for cut in range(len(wire) + 1):
                for limit in (0, 1, 2, 3, 4, 5, 10, 11, 12, 13, cut, cut + 1, 2**64-1):
                    expected.extend(fields(b"abc"+wire[:cut], 3, limit, width))
        expected.extend(fields(b"", 1, 0, width))
        subprocess.run([cli, "build", "-O2", hpack, app], check=True)
        assert subprocess.check_output([app]) == expected, record

    # Independently classify all possible first two and last two MQTT digits.
    def mqtt_result(digits):
        value = 0
        for i, byte in enumerate(digits):
            value += (byte % 128) * 128**i
            if byte < 128:
                if i and not byte:
                    return b"\xff"
                return bytes([i + 1]) + value.to_bytes(4, "big")
        return b"\xff" if len(digits) == 4 else b"\x00"

    mqtt = Path(work) / "mqtt_cases.lsyn"
    mqtt.write_bytes((Path(__file__).parent / "fixtures/header_mqtt.lsyn").read_bytes())
    subprocess.run([cli, "build", "-O2", mqtt, app], check=True)
    expected = bytearray()
    for i in range(65536):
        pair = i.to_bytes(2, "big")
        expected.extend(mqtt_result(pair))
        expected.extend(mqtt_result(b"\x81\xfe" + pair))
    assert subprocess.check_output([app]) == expected

    # Exercise every possible final mask, including the tenth group of UInt[64].
    width_case = Path(work) / "width.lsyn"
    for width in range(1, 65):
        width_case.write_text(f"@derive(BinaryHeader)\nstruct W:\n    @uleb128\n    n: UInt[{width}]\n")
        result = subprocess.check_output([cli, "prove", width_case, "W"])
        assert b"canonical ULEB128" in result and b"arbitrary input bytes" in result, (width, result)

    # All prefix widths, with and without room beyond the prefix.
    for width in range(1, 9):
        flags = f"    flags: UInt[{8-width}]\n" if width < 8 else ""
        for bits in (width, 64):
            width_case.write_text(f"@derive(BinaryHeader)\nstruct W:\n{flags}    @prefix_int\n    n: UInt[{bits}]\n")
            result = subprocess.check_output([cli, "prove", width_case, "W"])
            assert b"prefix integer" in result and b"arbitrary input bytes" in result, (width, bits, result)
            assert b"arbitrary start and read budget" in result, result
            if (width, bits) in ((1, 1), (1, 64), (2, 64), (8, 8), (8, 64)):
                width_case.write_text(width_case.read_text() + "    @length(n)\n    body: Bytes\n")
                result = subprocess.check_output([cli, "prove", width_case, "W"])
                assert b"arbitrary start and read budget" in result and b"length mismatch" in result, result

    # All 16 IHL values and all 65,536 total lengths over a fixed 64-byte buffer.
    assert ip.read_text().count("66 as UInt[64]") == 1
    ip.write_text(ip.read_text().replace("66 as UInt[64]", "65536 as UInt[64]"))
    subprocess.run([cli, "build", "-O2", ip, app], check=True)
    subprocess.run([app], check=True)

    # Independently derive signed values for all 65,536 poll/precision pairs.
    subset = "[0 as UInt[16], 127, 128, 255]"
    assert clocks.read_text().count(subset) == 2
    clocks.write_text(clocks.read_text().replace(subset, "range(0 as UInt[16], 256 as UInt[16])"))
    subprocess.run([cli, "build", "-O2", clocks, app], check=True)
    subprocess.run([app], check=True)

    # All method counts, including the empty offer and the first overflow.
    socks = Path(work) / "socks.lsyn"
    socks.write_bytes((examples / "protocol/standards/socks.lsyn").read_bytes()
                      + (Path(__file__).parent / "fixtures/header_socks.lsyn").read_bytes())
    subprocess.run([cli, "build", "-O2", socks, app], check=True)
    subprocess.run([app], check=True)

    # Native builds can also cover the Cartesian product of both byte lengths.
    # Check the final cut for each pair, in addition to all cuts sampled above.
    source = addresses.read_text()
    lengths, cuts = "[0, 1, 4, 6, 255]", "range(0 as UInt[64], n)"
    assert source.count(lengths) == 2 and source.count(cuts) == 1
    addresses.write_text(source.replace(lengths, "range(0 as UInt[64], 256 as UInt[64])")
                         .replace(cuts, "range(n - 1, n)"))
    subprocess.run([cli, "build", "-O2", addresses, app], check=True)
    subprocess.run([app], check=True)

    # LabelHead is private. Exercise the actual declaration in a temporary
    # copy of its module, without exposing it through the public DNS API.
    dns = Path(work) / "dns.lsyn"
    dns.write_text((examples / "protocol/standards/dns.lsyn").read_text() + """
@entry
function main():
    for i in range(0 as UInt[64], 65536 as UInt[64]):
        val word = i.try_as::[UInt[16]]().ok().value_or(0)
        val raw = word.to_be_bytes()
        val form = (i // 16384).try_as::[UInt[2]]().ok().value_or(0)
        val value = ((i // 256) % 64).try_as::[UInt[6]]().ok().value_or(0)
        val low = (i % 256).try_as::[UInt[8]]().ok().value_or(0)
        val short = LabelHead(form, value, None)
        val long = LabelHead(form, value, Some(low))
        if i >= 49152:
            assert scan_LabelHead(raw[:1]) == Ok(None)
            assert scan_LabelHead(raw) == Ok(Some((long, 2)))
            assert encode_LabelHead(short) == None
            assert encode_LabelHead(long) == Some(raw)
        else:
            assert scan_LabelHead(raw[:1]) == Ok(Some((short, 1)))
            assert scan_LabelHead(raw) == Ok(Some((short, 1)))
            assert encode_LabelHead(long) == None
            assert encode_LabelHead(short) == Some(raw[:1])
""")
    subprocess.run([cli, "build", "-O2", dns, app], check=True)
    subprocess.run([app], check=True)

    # Exhaust both uses of the 16-bit range: a short extension and a
    # nonminimal long extension. The fixture ends inside main.
    extended.write_text(extended.read_text() + r"""    for i in range(0 as UInt[64], 65536 as UInt[64]):
        val n = i.try_as::[UInt[63]]().ok().value_or(0)
        val pair = i.try_as::[UInt[16]]().ok().value_or(0).to_be_bytes()
        val short = b"\x82\x7e" + pair
        val masked = b"\x82\xfe" + pair
        if i < 126:
            assert wire.scan_Header(short) == Err(wire.HeaderReadError.InvalidSize)
            assert wire.scan_Header(masked) == Err(wire.HeaderReadError.InvalidSize)
        else:
            val plain = wire.Header(1, 0, 2, 0, n, None)
            val keyed = wire.Header(1, 0, 2, 1, n, Some(16909060))
            assert wire.scan_Header(short) == Ok(Some((plain, 4)))
            assert wire.scan_Header(masked) == Ok(None)
            assert wire.scan_Header(masked + key) == Ok(Some((keyed, 8)))
            assert wire.encode_Header(plain) == Some(short)
            assert wire.encode_Header(keyed) == Some(masked + key)
        assert wire.scan_Header(b"\x82\x7f" + i.to_be_bytes()) == Err(wire.HeaderReadError.InvalidSize)
""")
    subprocess.run([cli, "build", "-O2", extended, app], check=True)
    subprocess.run([app], check=True)

    # Exercise each representable delta and size without allocating a body
    # per size. The exact budget needs more input, one less must fail.
    coap.write_text(coap.read_text() + r"""    for i in range(0 as UInt[64], 65805 as UInt[64]):
        val (tag, extra) = option_parts(i)
        val delta = i.try_as::[UInt[32]]().ok().value_or(0)
        val raw = (tag << 4).to_be_bytes() + extra
        val field = Field(delta, 0, b"")
        assert encode_Field(field) == Some(raw)
        assert scan_Field(raw) == Ok(Some((field, raw.byte_length())))
        val head = tag.to_be_bytes() + extra
        val n = head.byte_length() + i
        if i > 0:
            assert scan_Field(head, 0, n) == Ok(None)
        assert scan_Field(head, 0, n - 1) == Err(FieldReadError.TooLarge)
""")
    subprocess.run([cli, "build", "-O2", coap, app], check=True)
    subprocess.run([app], check=True)

    # A marker is significant only at an option boundary inside the window.
    def packet(raw, size, budget):
        if size > budget:
            return b"L"
        if size > len(raw):
            return b"?"
        if size < 2 or 2 + (raw[0] & 15) > size:
            return b"L"
        cursor = 2 + (raw[0] & 15)
        count = 0
        payload = b""
        while cursor < size:
            tag = raw[cursor]
            cursor += 1
            if tag == 255:
                payload = raw[cursor:size]
                if not payload:
                    return b"I"
                break
            for nibble in (tag >> 4, tag & 15):
                if nibble == 15:
                    return b"I"
                width = max(0, nibble - 12)
                if cursor + width > size:
                    return b"I"
                amount = (nibble, 13, 269)[width] + int.from_bytes(raw[cursor:cursor + width], "big")
                cursor += width
            cursor += amount
            if cursor > size:
                return b"I"
            count += 1
        return b"S" + (size + 1).to_bytes(8, "big") + count.to_bytes(8, "big") + payload

    samples = [bytes([0, 1, tag, 255, 0, 255, 1]) for tag in range(256)]
    samples += [b"\x02\xff\xffx\x01\xff\x00\xff\xffx", b"\x00\x01\xdd\xff\x00" + b"x" * 13 + b"\xffz"]
    expected = bytearray()
    for sample in samples:
        for stop in range(len(sample) + 1):
            for size in range(len(sample) + 2):
                for budget in (0, size, 2**64 - 1):
                    expected.extend(packet(sample[:stop], size, budget))
    literals = ", ".join('b"' + ''.join(f'\\x{b:02x}' for b in sample) + '"' for sample in samples)
    coap.write_bytes((examples / "edge/src/coap.lsyn").read_bytes()
                     + (Path(__file__).parent / "fixtures/header_coap_packet.lsyn").read_bytes().replace(b"SAMPLES", literals.encode()))
    subprocess.run([cli, "build", "-O2", coap, app], check=True)
    assert subprocess.check_output([app]) == expected

    # Compare every tag and a matrix of partial headers, lengths and budgets.
    def option(raw, budget):
        for stop in (2, 4):
            if budget < stop:
                return b"L"
            if len(raw) < stop:
                return b"?"
        code = int.from_bytes(raw[:2], "big")
        size = int.from_bytes(raw[2:4], "big")
        if budget < size + 4:
            return b"L"
        if size != {7: 1, 8: 2, 14: 0}.get(code, size):
            return b"I"
        if len(raw) < size + 4:
            return b"?"
        return {7: b"P", 8: b"E", 9: b"R", 14: b"C"}.get(code, b"O") + raw[4:4 + size]

    expected = bytearray()
    for code in range(65536):
        expected.extend(option(code.to_bytes(2, "big") + b"\x00\x02\xfa\x31!", 6))
    for code in (7, 8, 9, 14, 15):
        for size in range(4):
            raw = code.to_bytes(2, "big") + size.to_bytes(2, "big") + b"\xfa\x31!"
            for stop in range(8):
                for budget in range(8):
                    expected.extend(option(raw[:stop], budget))

    # The outer window must exist in full before any option is read.
    # A short child inside a complete window is malformed, not pending.
    def window(raw, size, budget, message):
        if size > budget or size > 2**64 - 2:
            return b"L"
        if size > len(raw):
            return b"?"
        pos = 4 if message else 0
        if size < pos:
            return b"L"
        count = 0
        while pos < size:
            if size - pos < 4:
                return b"I"
            tag = int.from_bytes(raw[pos:pos + 2], "big")
            length = int.from_bytes(raw[pos + 2:pos + 4], "big")
            if length != {7: 1, 8: 2, 14: 0}.get(tag, length):
                return b"I"
            pos += 4 + length
            if pos > size:
                return b"I"
            count += 1
        return b"S" + (1 + size).to_bytes(8, "big") + count.to_bytes(8, "big")

    fields = [b"\0\x07\0\x01\xff", b"\0\x08\0\x02ab", b"\0\x09\0\x03abc",
              b"\0\x0e\0\0", b"\xff\xff\0\x02xy"]
    samples = [b"", b"".join(fields), fields[3] * 4, fields[0] + b"\0\x08\0\x01x",
               fields[4] + b"\0\x09\xff\xff", b"\0\x0e\0\x01!", b"\0\x07\0\0"]
    samples += [b"\x01ABC" + x for x in samples]
    for sample in samples:
        for stop in range(len(sample) + 1):
            for size in range(len(sample) + 2):
                for budget in (0, size, 2**64 - 1):
                    for message in (False, True):
                        expected.extend(window(sample[:stop], size, budget, message))
    literals = ", ".join('b"' + ''.join(f'\\x{b:02x}' for b in sample) + '"' for sample in samples)
    dhcp = Path(work) / "dhcpv6.lsyn"
    dhcp.write_bytes((examples / "protocol/standards/dhcpv6.lsyn").read_bytes()
                     + (Path(__file__).parent / "fixtures/header_dhcp.lsyn").read_bytes().replace(b"SAMPLES", literals.encode()))
    subprocess.run([cli, "build", "-O2", dhcp, app], check=True)
    assert subprocess.check_output([app]) == expected

    # HTTP/2 control frames. Individual packed bytes have their own budget checks.
    def control_result(kind, size, available, budget):
        for stop in (3, 4, 5, 6, 7, 8, 9):
            if budget < stop:
                return b"L"
            if available < stop:
                return b"?"
        if budget < 9 + size:
            return b"L"
        if kind in (3, 6) and size != {3: 4, 6: 8}[kind]:
            return b"I"
        if available < 9 + size:
            return b"?"
        # A nested record waits for its entire declared region, even on error.
        if (kind == 7 and size < 8) or (kind == 8 and size != 4):
            return b"I"
        data = b"\x80\x00\x00\x01\xfa\x31\x55\x99abc"[:size]
        if kind == 7:
            return b"G" + data[4:]
        if kind == 8:
            return b"W"
        return {3: b"R", 6: b"P"}.get(kind, b"O") + data

    expected = bytearray()
    for kind in range(256):
        for size in range(12):
            expected.extend(control_result(kind, size, 29, 30))
    for kind in (3, 6, 7, 8, 255):
        for size in range(12):
            for available in range(21):
                for budget in range(21):
                    expected.extend(control_result(kind, size, available, budget))

    control = Path(work) / "control.lsyn"
    control.write_bytes((http2 / "control.lsyn").read_bytes()
                        + (Path(__file__).parent / "fixtures/header_control.lsyn").read_bytes())
    subprocess.run([cli, "build", "-O2", control, app], check=True)
    assert subprocess.check_output([app]) == expected

    # Reference the original word-by-word precedence, without a row fast path.
    def report_status(sender, count, available, budget):
        pos = 0
        prefix = [1, 1, 2, 4] + ([4] * 5 if sender else [])
        for width in prefix:
            pos += width
            if pos > budget:
                return b"L"
            if pos > available:
                return b"?"
        if count > budget - pos:
            return b"L"
        for width in [4, 1, 3, 4, 4, 4, 4] * count:
            pos += width
            if pos > budget:
                return b"L"
            if pos > available:
                return b"?"
        return b"S" + (pos + 1).to_bytes(8, "big")

    expected = bytearray()
    for count in range(32):
        for sender in (True, False):
            size = (28 if sender else 8) + count * 24
            for i in range(count):
                loss = 2**23 - 1 if i % 2 else -(2**23)
                expected.extend(loss.to_bytes(4, "big", signed=True))
            for available, budget in ((size + 4, size), (size - 1, size), (size, size - 1)):
                expected.extend(report_status(sender, count, available, budget))
            if count == 2:
                for available in range(size + 1):
                    for budget in range(size + 1):
                        expected.extend(report_status(sender, count, available, budget))

    rtcp = Path(work) / "rtcp.lsyn"
    rtcp.write_bytes((examples / "protocol/standards/rtcp.lsyn").read_bytes()
                     + (Path(__file__).parent / "fixtures/header_rtcp.lsyn").read_bytes())
    subprocess.run([cli, "build", "-O2", rtcp, app], check=True)
    assert subprocess.check_output([app]) == expected

    # The same bytes must remain payload when the extension flag is clear.
    def rtp_status(cc, extended, count, available, budget):
        pos = 12 + cc * 4
        stops = [1, 2, 4, 8, 12, pos]
        if extended:
            stops.extend([pos + 2, pos + 4, pos + 4 + 4 * count])
        for end in stops:
            if budget < end:
                return b"L"
            if available < end:
                return b"?"
        result = b"S" + (end + 1).to_bytes(8, "big")
        result += b"".join(bytes((0, 1, 2, i)) for i in range(cc))
        if not extended:
            return result + b"N"
        return result + b"X\xbe\xde" + b"".join(bytes((170, 85, 0, i)) for i in range(count))

    expected = bytearray()
    for cc in range(16):
        for extended in (False, True):
            for count in range(4):
                size = 12 + cc * 4 + 4 + count * 4 + 4
                expected.extend(rtp_status(cc, extended, count, size, 100))
                if cc == 2:
                    for available in range(size + 1):
                        for budget in range(size + 1):
                            expected.extend(rtp_status(cc, extended, count, available, budget))
            if extended:
                for budget in (300000, 262143):
                    expected.extend(rtp_status(cc, True, 65535, 16 + cc * 4, budget))

    rtp = Path(work) / "rtp.lsyn"
    rtp.write_bytes((examples / "protocol/standards/rtp.lsyn").read_bytes()
                    + (Path(__file__).parent / "fixtures/header_rtp.lsyn").read_bytes())
    subprocess.run([cli, "build", "-O2", rtp, app], check=True)
    assert subprocess.check_output([app]) == expected

    # Independent byte, word and row boundaries. Use a nonzero starting offset.
    def batch_status(raw, budget):
        pos = 0

        def take(n):
            nonlocal pos
            pos += n
            if pos > budget:
                raise ValueError(b"L")
            if pos > len(raw):
                raise ValueError(b"?")
            return raw[pos - n:pos]

        try:
            if budget >= 2 and raw and not b"T2".startswith(raw[:2]):
                return b"M"
            take(2)
            result = take(2)
            title = take(take(1)[0])
            try:
                title.decode("utf-8", "strict")
            except UnicodeDecodeError as error:
                return b"U" + (6 + error.start).to_bytes(8, "big")
            result += title
            count = int.from_bytes(take(2), "big")
            if count > budget - pos:
                return b"L"
            for _ in range(count):
                result += take(4)
                value = int.from_bytes(take(2), "little", signed=True)
                result += value.to_bytes(4, "big", signed=True)
            count = take(1)[0]
            if 2 * count > budget - pos:
                return b"L"
            for _ in range(count):
                result += take(2)[::-1]
            return b"S" + (1 + pos).to_bytes(8, "big") + result
        except ValueError as error:
            return error.args[0]

    samples = [b"X2", b"T3", b"T2ab\0\xff\xff", b"T2ab\0\0\0\xff"]
    for title in (b"", "Я".encode(), b"a\xc2", b"\xf0\x90\x80\x80"):
        for nr, nc in ((0, 0), (0, 2), (2, 0), (2, 3)):
            rows = b"abcd\x00\x80efgh\xff\x7f"[:6 * nr]
            ids = b"ABCDEF"[:2 * nc]
            samples.append(b"T2ab" + bytes([len(title)]) + title + nr.to_bytes(2, "big") +
                           rows + bytes([nc]) + ids + b"tail")
    expected = bytearray()
    for sample in samples:
        for stop in range(len(sample) + 1):
            for budget in range(len(sample) + 2):
                expected.extend(batch_status(sample[:stop], budget))
            expected.extend(batch_status(sample[:stop], 500000))
    literals = ", ".join('b"' + ''.join(f'\\x{b:02x}' for b in sample) + '"' for sample in samples)
    batch = Path(work) / "batch.lsyn"
    source = (examples / "protocol/batch.lsyn").read_text().split("@entry")[0]
    driver = (fixtures / "header_batch.lsyn").read_text()
    batch.write_text(source + driver.replace("SAMPLES", literals))
    subprocess.run([cli, "build", "-O2", batch, app], check=True)
    assert subprocess.check_output([app]) == expected


# Exhaust both the packed metadata byte and the next possible signature
# at every record boundary, including the conditional fourth record.
with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "signatures.lsyn"
    app = Path(work) / "signatures"
    schema = (examples / "protocol/header_nested.lsyn").read_text().split("function packet(")[0]
    src.write_text(schema + r'''function signatures(prefix: Bytes):
    assert scan_Envelope(prefix) == Ok(None)
    for i in range(0 as UInt[64], 256 as UInt[64]):
        val byte = i.try_as::[UInt[8]]().ok().value_or(0).to_be_bytes()
        if i == 73:
            assert scan_Envelope(prefix + byte) == Ok(None)
        else:
            assert scan_Envelope(prefix + byte) == Err(EnvelopeReadError.BadMagic)

@entry
function main():
    for i in range(0 as UInt[64], 256 as UInt[64]):
        val byte = i.try_as::[UInt[8]]().ok().value_or(0)
        val count = byte & 3
        val prefix = b"\x00\x00" + byte.to_be_bytes() + b"ABC"
        if count == 0:
            val flags = (byte >> 2).try_as::[UInt[6]]().ok().value_or(0)
            val meta = Meta(flags, 0, Array(65, 66, 67))
            assert scan_Envelope(prefix) == Ok(Some((Envelope(0, meta, b"", [], None), 6)))
        else:
            val data = prefix + b"xyz"[:count as UInt[64]]
            signatures(data)
            if count >= 2:
                signatures(data + b"I\x03abc")
            if count == 3:
                signatures(data + b"I\x03abcI\x00")
                signatures(data + b"I\x03abcI\x00I\x01z")
''')
    subprocess.run([cli, "build", "-O2", src, app], check=True)
    subprocess.run([app], check=True)

    # Compare each cut and budget against an independent field cursor.
    # A header limit covers the prefix and records, a frame limit only the body.
    def envelope_status(raw, budget, frame):
        pos = 0

        def take(size):
            nonlocal pos
            pos += size
            if not frame and pos > budget:
                raise ValueError(b"L")
            if pos > len(raw):
                raise ValueError(b"?")
            return raw[pos - size:pos]

        try:
            total = int.from_bytes(take(2), "big")
            count = take(1)[0] & 3
            take(3)
            take(count)
            if not frame and budget - pos < count:
                return b"L"
            for _ in range(count + (count == 3)):
                if take(1) != b"I":
                    return b"M"
                take(take(1)[0])
            if frame:
                if total < pos:
                    return b"X"
                if total - pos > budget:
                    return b"L"
                take(total - pos)
            return b"S" + (1 + pos).to_bytes(8, "big")
        except ValueError as error:
            return error.args[0]

    samples = []
    for count in range(4):
        prefix = bytes([0xbc + count]) + b"ABC" + b"xyz"[:count]
        for field in (b"I\x03abc", b"I\0", b"I\x01z", b"I\x02hi")[:count + (count == 3)]:
            samples.append(b"\x00\x01" + prefix + b"!")
            prefix += field
        for total in (1, len(prefix) + 2, len(prefix) + 5, 65535):
            samples.append(total.to_bytes(2, "big") + prefix + b"abc!")
    expected = bytearray()
    for sample in samples:
        for stop in range(len(sample) + 1):
            for budget in range(len(sample) + 2):
                for frame in (False, True):
                    expected.extend(envelope_status(sample[:stop], budget, frame))
    driver = r'''function outcome(raw: Bytes, budget: UInt[64]) -> Bytes:
    val header = match scan_Envelope(raw, 1, budget):
        case Ok(Some((value, end))):
            assert encode_Envelope(value) == Some(raw[1:end])
            b"S" + end.to_be_bytes()
        case Ok(None):
            b"?"
        case Err(EnvelopeReadError.TooLarge):
            b"L"
        case Err(EnvelopeReadError.BadMagic):
            b"M"
        case _:
            b"!"
    match scan_frame_Envelope(raw, 1, budget):
        case Ok(Some((value, body, end))):
            assert encode_Envelope(value).value_or(b"") + body == raw[1:end]
            return header + b"S" + end.to_be_bytes()
        case Ok(None):
            return header + b"?"
        case Err(EnvelopeReadError.TooLarge):
            return header + b"L"
        case Err(EnvelopeReadError.BadMagic):
            return header + b"M"
        case Err(EnvelopeReadError.InvalidSize):
            return header + b"X"
        case _:
            return header + b"!"

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    for sample in [SAMPLES]:
        val raw = b"!" + sample
        for stop in range(1 as UInt[64], raw.byte_length() + 1):
            for budget in range(0 as UInt[64], raw.byte_length() + 1):
                stdout.write_bytes(outcome(raw[:stop], budget))?
    return Ok(ExitStatus(0))
'''
    # Reversing just the total field and the decoder's byte order must
    # preserve the oracle for every cut, offset, budget and error.
    for little in (False, True):
        header = schema
        if little:
            header = schema.replace("total: UInt[16]", "@little_endian\n    total: UInt[16]")
            assert header != schema
        words = [raw[1::-1] + raw[2:] if little else raw for raw in samples]
        literals = ", ".join('b"' + ''.join(f'\\x{b:02x}' for b in sample) + '"' for sample in words)
        src.write_text(header + driver.replace("SAMPLES", literals))
        subprocess.run([cli, "build", "-O2", src, app], check=True)
        assert subprocess.check_output([app]) == expected
