"""Check every UDP length against a fixed input in all execution modes."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
examples = Path(__file__).resolve().parents[2] / "examples"

with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    case = tmp / "case.lsyn"
    udp_source = examples / "protocol/standards/udp.lsyn"
    assert b"length underflow and arbitrary input bytes" in subprocess.check_output(
        [cli, "prove", udp_source, "Datagram"])
    (tmp / "udp.lsyn").write_bytes(udp_source.read_bytes())
    # All declared lengths over a fixed 12-byte input, independent of encode_Datagram.
    case.write_text(r"""import udp

@entry
function main():
    for cut in range(0 as UInt[64], 8 as UInt[64]):
        assert udp.scan_Datagram(b"\x00\x01\x00\x02\x00\x07\x00\x03"[:cut]) == Ok(None)
    for i in range(0 as UInt[64], 65536 as UInt[64]):
        val n = i.try_as::[UInt[16]]().ok().value_or(0)
        val raw = b"\x00\x01\x00\x02" + n.to_be_bytes() + b"\x00\x03test"
        val found = udp.scan_Datagram(raw)
        if i < 8:
            assert found == Err(udp.DatagramReadError.InvalidSize)
        elif i > 12:
            assert found == Ok(None)
        else:
            assert found == Ok(Some((udp.Datagram(udp.Header(1, 2, n, 3), raw[8:i]), i)))
""")
    app = tmp / "app"
    subprocess.run([cli, "build", "-O2", case, app], check=True)
    for command in ([cli, "start", case], [cli, "start-jit", case], [app]):
        assert subprocess.check_output(command) == b"", command
