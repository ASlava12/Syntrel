"""Generate and execute codecs against an independent byte-level oracle."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
folder = Path(__file__).resolve().parent
kv = folder.parent / "kv"


def literal(data):
    return 'b"' + ''.join(f'\\x{byte:02x}' for byte in data) + '"'


def exercise(tmp, generator, fmt, magic, limit):
    width = int(fmt[1:3]) // 8
    order = "big" if fmt.endswith("be") else "little"

    def header(n):
        return literal(magic.encode() + n.to_bytes(width, order))

    spec = tmp / "contract.json"
    spec.write_text(json.dumps(dict(length=fmt, magic=magic, max_payload=limit)))
    (tmp / "wire.lsyn").write_bytes(subprocess.check_output([generator, spec]))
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
    var small = wire.Decoder(4)
    assert small.push({header(5)}) == Err(wire.Fault.TooLarge)
    return Ok(ExitStatus(0))
''')
    subprocess.run([cli, "start", main], check=True)
    subprocess.run([cli, "build", "-O2", main, tmp / "check"], check=True)
    subprocess.run([tmp / "check"], check=True)


with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    generator = tmp / "generate"
    subprocess.run([cli, "build", "-O2", folder / "generate.lsyn", generator], check=True)
    tracked = (kv / "src/wire.lsyn").read_bytes()
    for cmd in [[generator], [cli, "start", folder / "generate.lsyn"]]:
        assert subprocess.check_output(cmd + [kv / "wire.json"]) == tracked, "regenerate KV wire.lsyn"
    for change in [dict(max_payload=65536), dict(length="int"), dict(extra=True),
                   dict(magic='x"'), dict(magic="\\n"), dict(max_payload=-1)]:
        path = tmp / "bad.json"
        path.write_text(json.dumps(dict(magic="KV1", length="u16be", max_payload=32) | change))
        result = subprocess.run([generator, path], capture_output=True)
        assert result.returncode == 2 and result.stderr and not result.stdout, change
    for fmt in ["u16be", "u16le", "u32be", "u32le"]:
        exercise(tmp, generator, fmt, "" if fmt.endswith("le") else "KV1",
                 65535 if "16" in fmt else 4294967295)
