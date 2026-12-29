"""Generate and execute codecs against an independent byte-level oracle."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
folder = Path(__file__).resolve().parent
kv = folder.parent / "kv"


def literal(data):
    return 'b"' + ''.join(f'\\x{byte:02x}' for byte in data) + '"'


def exercise(tmp, generator, fmt, magic, limit):
    width = 1 if fmt == "u8" else int(fmt[1:3]) // 8
    order = "big" if fmt.endswith("be") else "little"

    def header(n):
        return literal(magic.encode() + n.to_bytes(width, order))

    spec = tmp / "contract.json"
    spec.write_text(json.dumps(dict(length=fmt, magic=magic, max_payload=limit)))
    (tmp / "wire.lsyn").write_bytes(subprocess.check_output([generator, spec]))
    checks = ""
    if limit < (1 << (width * 8)) - 1:
        checks += f"""
    var capped = wire.Decoder({limit + 1})
    assert capped.push({header(limit + 1)}) == Err(wire.Fault.TooLarge)
    assert wire.length({header(limit + 1)}) == Err(wire.Fault.TooLarge)
"""
    if magic:
        checks += """
    var invalid = wire.Decoder()
    assert invalid.push(b"!") == Err(wire.Fault.Invalid)
"""
    main = tmp / "check.lsyn"
    main.write_text(f'''import wire

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    assert wire.prefix({limit}) == Some({header(limit)})
    assert wire.prefix({limit + 1}) == None
    assert wire.length({header(limit)}) == Ok({limit})
    assert wire.length(b"") == Err(wire.Fault.Invalid)
    var decoder = wire.Decoder()
    val payload = b"KV1\\x00\\xff"
    val packet = {header(5)} + payload
    val tail = {header(0)}
    for i in range(0 as UInt[64], packet.byte_length()):
        for j in range(i, packet.byte_length()):
            assert decoder.push(packet[:i]) == Ok(None)
            assert decoder.push(packet[i:j]) == Ok(None)
            assert decoder.push(packet[j:] + tail) == Ok(Some((payload, tail)))
            assert decoder.push(tail) == Ok(Some((b"", b"")))
    assert decoder.is_empty()
    val both = b"xx" + packet + tail
    val next = 2 + packet.byte_length()
    assert decoder.push_at(both, 2) == Ok(Some((payload, next)))
    assert decoder.push_at(both, next) == Ok(Some((b"", both.byte_length())))
    assert decoder.is_empty()
{checks}
    var small = wire.Decoder(4)
    assert small.push({header(5)}) == Err(wire.Fault.TooLarge)
    return Ok(ExitStatus(0))
''')
    subprocess.run([cli, "start", main], check=True)
    subprocess.run([cli, "start-jit", main], check=True)
    subprocess.run([cli, "build", "-O2", main, tmp / "check"], check=True)
    subprocess.run([tmp / "check"], check=True)


def run_modes(tmp, source):
    main = tmp / "check.lsyn"
    main.write_text(source)
    for mode in ("start", "start-jit"):
        subprocess.run([cli, mode, main], check=True)
    subprocess.run([cli, "build", "-O2", main, tmp / "check"], check=True)
    subprocess.run([tmp / "check"], check=True)


def typed(tmp, generator):
    path = folder / "telemetry.json"
    code = subprocess.check_output([generator, path])
    assert code == (folder / "wire.lsyn").read_bytes()
    assert code == subprocess.check_output([cli, "start", folder / "generate.lsyn", path])
    (tmp / "wire.lsyn").write_bytes(code)
    assert subprocess.check_output([cli, "start", folder / "telemetry.lsyn"]).decode() == "Север -125\n"

    station = "雪🌡".encode()
    sample = b"\0\xffT1"
    fixed = struct.pack(">BI", 254, 0x01020304) + struct.pack("<h", -125)
    body = fixed + struct.pack(">H", len(station)) + station + struct.pack("<I", len(sample)) + sample
    packet = b"T1" + struct.pack(">I", len(body)) + body
    run_modes(tmp, f'''import wire

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val expected = wire.Message(254, 16909060, -125, "雪🌡", {literal(sample)})
    val packet = {literal(packet)}
    val data = {literal(body)}
    assert wire.encode(expected) == Some(packet)
    assert wire.decode(packet) == Ok(expected)
    assert wire.decode(packet + packet) == Err(wire.Fault.Invalid)
    assert wire.decode(b"XX" + packet[2:]) == Err(wire.Fault.Invalid)
    assert wire.decode_body(data) == Some(expected)
    for i in range(0 as UInt[64], data.byte_length()):
        assert wire.decode_body(data[:i]) == None
    assert wire.decode_body(data + b"x") == None
    assert wire.decode_body(data[:9] + b"\\xff" + data[10:]) == None
    assert wire.decode_body(data[:16] + b"\\xff\\xff\\xff\\xff") == None
    var decoder = wire.Decoder()
    for i in range(0 as UInt[64], packet.byte_length()):
        assert wire.decode(packet[:i]) == Err(wire.Fault.Invalid)
        assert decoder.push_message(packet[:i]) == Ok(None)
        assert decoder.push_message(packet[i:] + packet) == Ok(Some((expected, packet)))
    val joined = packet + packet
    assert decoder.push_message_at(joined) == Ok(Some((expected, packet.byte_length())))
    assert decoder.push_message_at(joined, packet.byte_length()) == Ok(Some((expected, joined.byte_length())))
    assert decoder.is_empty()
    assert decoder.push_message(b"T1\\x00\\x00\\x00\\x01x" + packet) == Err(wire.Fault.Invalid)
    val empty = wire.Message(0, 0, 0, "", b"")
    assert wire.decode_body({literal(bytes(13))}) == Some(empty)
    var text = "a"
    for i in range(0 as UInt[64], 16 as UInt[64]):
        text = text + text
    assert wire.encode(wire.Message(0, 0, 0, text, b"")) == None
    return Ok(ExitStatus(0))
''')

    # Generate independent fixed-width golden vectors, including signed minima.
    fields, values, raw = [], [], bytearray()
    for bits in (8, 16, 32, 64):
        for signed in (False, True):
            for order in ([""] if bits == 8 else ["be", "le"]):
                kind = ("i" if signed else "u") + str(bits) + order
                fields.append(dict(name="field_" + kind, kind=kind))
                value = -(1 << (bits - 1)) if signed else (1 << bits) - 1
                values.append(str(value))
                raw.extend(value.to_bytes(bits // 8, "little" if order == "le" else "big", signed=signed))
    spec = tmp / "typed.json"
    spec.write_text(json.dumps(dict(magic="", length="u16le", max_payload=len(raw), fields=fields)))
    (tmp / "wire.lsyn").write_bytes(subprocess.check_output([generator, spec]))
    run_modes(tmp, f'''import wire

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val expected = wire.Message({", ".join(values)})
    assert wire.encode(expected) == Some({literal(struct.pack("<H", len(raw)) + raw)})
    assert wire.decode_body({literal(raw)}) == Some(expected)
    return Ok(ExitStatus(0))
''')

    # Both variable-length kinds also work in the opposite byte orders.
    fields = [dict(name="data", kind="bytes16be"), dict(name="size", kind="text32le")]
    spec.write_text(json.dumps(dict(magic="", length="u16be", max_payload=9, fields=fields)))
    (tmp / "wire.lsyn").write_bytes(subprocess.check_output([generator, spec]))
    run_modes(tmp, '''import wire

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val value = wire.Message(b"x", "Я")
    val body = b"\\x00\\x01x\\x02\\x00\\x00\\x00\\xd0\\xaf"
    assert wire.encode(value) == Some(b"\\x00\\x09" + body)
    assert wire.encode(wire.Message(b"xx", "Я")) == None
    assert wire.decode_body(body) == Some(value)
    return Ok(ExitStatus(0))
''')


with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    generator = tmp / "generate"
    subprocess.run([cli, "build", "-O2", folder / "generate.lsyn", generator], check=True)
    # Keep the optional schema generator interoperable with the native KV header.
    contract = folder / "kv.json"
    old = subprocess.check_output([generator, contract])
    assert old == subprocess.check_output([cli, "start", folder / "generate.lsyn", contract])
    (tmp / "legacy.lsyn").write_bytes(old.replace(b"module wire", b"module legacy", 1))
    (tmp / "wire.lsyn").write_bytes((kv / "src/wire.lsyn").read_bytes())
    run_modes(tmp, r'''import wire
import legacy

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    assert wire.HEADER == legacy.HEADER and wire.LIMIT == legacy.LIMIT
    for size in [0 as UInt[64], 1, 255, 256, 65535, 65536, 8388608]:
        val header = wire.prefix(size).value_or(b"")
        assert legacy.prefix(size) == Some(header)
        assert wire.length(header) == Ok(size)
        assert legacy.length(header) == Ok(size)
    assert wire.prefix(8388609) == None
    assert wire.length(b"KV2\x00\x00\x00\x00") == Err(wire.Fault.Invalid)
    assert wire.length(b"KV1\xff\xff\xff\xff") == Err(wire.Fault.TooLarge)
    val packet = wire.prefix(3).value_or(b"") + b"a\x00b"
    var decoder = wire.Decoder(3)
    for split in range(0 as UInt[64], packet.byte_length()):
        assert decoder.push(packet[:split]) == Ok(None)
        assert decoder.push(packet[split:] + packet) == Ok(Some((b"a\x00b", packet)))
        assert decoder.is_empty()
    assert decoder.push(b"KV") == Ok(None)
    assert decoder.push(b"2") == Err(wire.Fault.Invalid)
    assert decoder.push(b"1\x00\x00\x00\x04") == Err(wire.Fault.TooLarge)
    assert decoder.push(packet[2:]) == Ok(Some((b"a\x00b", b"")))
    val batch = b"!" + wire.prefix(0).value_or(b"") + packet
    assert decoder.push_at(batch, 1) == Ok(Some((b"", 8 as UInt[64])))
    assert decoder.push_at(batch, 8) == Ok(Some((b"a\x00b", batch.byte_length())))
    var large = wire.Decoder(4294967295)
    assert large.push(b"KV1\x00\x80\x00\x01") == Err(wire.Fault.TooLarge)
    assert large.is_empty()
    assert large.push(wire.prefix(wire.LIMIT).value_or(b"")) == Ok(None)
    assert not large.is_empty() and decoder.is_empty()
    return Ok(ExitStatus(0))
''')
    for change in [dict(max_payload=65536), dict(length="int"), dict(extra=True),
                   dict(magic='x"'), dict(magic="\\n"), dict(max_payload=-1)]:
        path = tmp / "bad.json"
        path.write_text(json.dumps(dict(magic="KV1", length="u16be", max_payload=32) | change))
        result = subprocess.run([generator, path], capture_output=True)
        assert result.returncode == 2 and result.stderr and not result.stdout, change
    for fmt in ["u16be", "u16le", "u32be", "u32le"]:
        exercise(tmp, generator, fmt, "" if fmt.endswith("le") else "KV1",
                 65535 if "16" in fmt else 4294967295)

    exercise(tmp, generator, "u8", "M", 254)
    for bits in (24, 40, 48, 56, 64):
        for order in ("be", "le"):
            exercise(tmp, generator, f"u{bits}{order}", "T1", (1 << bits) - 2)
    for bits in (8, 24, 40, 48, 56):
        fmt = "u8" if bits == 8 else f"u{bits}le"
        path.write_text(json.dumps(dict(magic="", length=fmt, max_payload=1 << bits)))
        result = subprocess.run([generator, path], capture_output=True)
        assert result.returncode == 2 and b"does not fit" in result.stderr and not result.stdout

    typed(tmp, generator)
    field = dict(name="id", kind="u16be")
    for bad in [[], [field, field], [dict(field, name="if")], [dict(field, name="4a")],
                [dict(field, name="a\nb")], [dict(field, kind="u8le")], [dict(field, kind="i32")],
                [dict(field, extra=True)], [dict(name="x")], [dict(field, kind="bytes64le")],
                [dict(field, kind="u64be")]]:
        path.write_text(json.dumps(dict(magic="", length="u16be", max_payload=4, fields=bad)))
        result = subprocess.run([generator, path], capture_output=True)
        assert result.returncode == 2 and result.stderr and not result.stdout, bad
