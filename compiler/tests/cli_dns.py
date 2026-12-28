"""Wire-level DNS examples using independent offsets and network byte order."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve().parents[2] / "examples/protocol/standards/dns_check.lsyn"


def rr(owner, kind, ttl, payload):
    return owner + struct.pack("!HHIH", kind, 1, ttl, len(payload)) + payload


question = b"\x03www\x07example\x03org\0" + struct.pack("!HH", 1, 1)
host = b"\xc0\x0c"    # offset 12, www.example.org
zone = b"\xc0\x10"    # offset 16, example.org
simple = (struct.pack("!6H", 0x1234, 0x8180, 1, 1, 0, 0) + question
          + rr(host, 1, 300, bytes([192, 0, 2, 1])))

packet = struct.pack("!6H", 1, 0x8400, 1, 2, 2, 2) + question
alias = struct.pack("!H", 0xc000 + len(packet) + 12)
packet += rr(host, 5, 60, b"\x04edge" + zone)
packet += rr(alias, 1, 120, bytes([192, 0, 2, 2]))
ns = struct.pack("!H", 0xc000 + len(packet) + 12)
packet += rr(zone, 2, 3600, b"\x02ns" + zone)
packet += rr(zone, 6, 600, ns + b"\x05admin" + zone + struct.pack("!5I", 1, 7200, 600, 86400, 300))
packet += rr(ns, 28, 60, bytes.fromhex("20010db8 00000000 00000000 00000001"))
packet += rr(b"\0", 65280, 1, b"\xc0\x0c")  # opaque bytes, not a name

with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "dns"
    subprocess.run([cli, "build", "-O2", source, app], check=True)
    for command in [[cli, "start", source], [cli, "start-jit", source], [app]]:
        data = subprocess.check_output(command)
        assert data == simple + packet, (command, data.hex(), (simple + packet).hex())
