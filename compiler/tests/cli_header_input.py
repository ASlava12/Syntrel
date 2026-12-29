"""Check the stronger arbitrary-input contract and nested signature failures."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
examples = Path(__file__).resolve().parents[2] / "examples"
for source, names in {
    "edge/http/http2/control": "Window",
    "edge/http/http2/fragments": "Priority",
    "edge/http/http2/frame": "Header Wire",
    "edge/http/http2/settings": "Setting",
    "edge/http/websocket/registry_check": "Tag",
    "protocol/batch": "Reading",
    "protocol/header_bench": "Record",
    "protocol/header_nested": "Item",
    "protocol/read_frames": "Packet",
    "protocol/standards/arp": "Packet",
    "protocol/standards/dhcpv6": "Header RelayHeader",
    "protocol/standards/dns": "Header QuestionFields RecordHeader SoaTimes",
    "protocol/standards/ethernet": "Tag",
    "protocol/standards/ipv6": "Header Packet",
    "protocol/standards/ntp": "Timestamp",
    "protocol/standards/rtcp": "Common Reception",
    "protocol/standards/socks": "Selection",
    "protocol/standards/udp": "Header Datagram",
}.items():
    for name in names.split():
        result = subprocess.check_output([cli, "prove", examples / (source + ".lsyn"), name])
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
    for case in (src, addresses):
        subprocess.run([cli, "build", "-O2", case, app], check=True)
        for command in ([cli, "start", case], [cli, "start-jit", case], [app]):
            subprocess.run(command, check=True)

    # Native builds can also cover the Cartesian product of both byte lengths.
    # Check the final cut for each pair, in addition to all cuts sampled above.
    source = addresses.read_text()
    lengths, cuts = "[0, 1, 4, 6, 255]", "range(0 as UInt[64], n)"
    assert source.count(lengths) == 2 and source.count(cuts) == 1
    addresses.write_text(source.replace(lengths, "range(0 as UInt[64], 256 as UInt[64])")
                         .replace(cuts, "range(n - 1, n)"))
    subprocess.run([cli, "build", "-O2", addresses, app], check=True)
    subprocess.run([app], check=True)
