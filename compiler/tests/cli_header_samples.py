"""Generate and replay ordinary Syntrel tests against Edge's HTTP/2 codec."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
edge = Path(__file__).resolve().parents[2] / "examples/edge/http/http2"


def run(*args, error=None):
    result = subprocess.run([cli, *args], cwd=root, text=True, capture_output=True)
    if error:
        assert result.returncode and error in result.stderr and not result.stdout, result
    else:
        assert result.returncode == 0, result
    return result.stdout


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    shutil.copy(edge / "frame.lsyn", root)
    samples = ("samples", "frame.lsyn", "Header")
    suite = run(*samples)
    assert suite.count("@test") == 12
    assert suite == run(*samples)
    assert r'b"\x00\x00\x00\x00\x00\x80\x00\x00\x00"' in suite
    assert r'b"\x00\x00\x00\x00\x00\x7f\xff\xff\xff"' in suite
    case = run(*samples, "frame_one")
    assert case.count("@test") == 1 and case[case.index("@test"):] in suite
    assert r'b"\x00\x00\x01\xa5\xa5\xa5\xa5\xa5\xa5"' in case
    (root / "one_test.lsyn").write_text(case)
    # The adapter ignores the reserved bit on input and clears it on output.
    (root / "all_test.lsyn").write_text(suite + r'''
@test
function edge_adapter():
    val raw = b"\x00\x00\x01\xa5\xa5\xa5\xa5\xa5\xa5A"
    val value = codec.Frame(165, 165, 0x25a5a5a5, b"A")
    assert codec.scan(raw) == Ok(Some((value, 10)))
    assert codec.encode(value) == Ok(raw[:5] + b"\x25" + raw[6:])
''')
    for backend in ("--both", "--aot"):
        assert "13 passed" in run("test", backend, "all_test.lsyn")
        assert "1 passed" in run("test", backend, "one_test.lsyn")

    run(*samples, "missing", error="unknown sample")
    wire = ("samples", "frame.lsyn", "Wire")
    packets = run(*wire)
    assert packets.count("@test") == 6
    assert r'b"\x00\x00\xff\xa5\xa5\xa5\xa5\xa5\xa5"' in packets
    assert r'b"\x00\x01\x00\xa5\xa5\xa5\xa5\xa5\xa5"' in packets
    assert r'b"\xff\xff\xff\x00\x00\x00\x00\x00\x00"' in packets
    binary = run(*wire, "payload_binary")
    assert binary.count("@test") == 1 and binary[binary.index("@test"):] in packets
    assert r'b"\x00\xff\x21"' in binary
    assert "codec.Header(3, 165, 165, 1, 631612837)" in binary
    (root / "wire_test.lsyn").write_text(packets)
    (root / "binary_test.lsyn").write_text(binary)
    for backend in ("--both", "--aot"):
        assert "6 passed" in run("test", backend, "wire_test.lsyn")
        assert "1 passed" in run("test", backend, "binary_test.lsyn")

    # The length source can be a packed field or a full-width word.
    template = """module packet
@derive(BinaryHeader)
public struct Packet:
    kind: UInt[{kind}]
    size: UInt[{width}]
    @length(size)
    data: Bytes
"""
    for width, count in ((1, 3), (8, 5), (64, 6)):
        source = template.format(kind=7 if width == 1 else 8, width=width)
        (root / "packet.lsyn").write_text(source)
        tests = run("samples", "packet.lsyn", "Packet")
        assert tests.count("@test") == count
        assert ("payload_256" in tests) == (width > 8)
        (root / "packet_test.lsyn").write_text(tests)
        assert f"{count} passed" in run("test", "--both", "packet_test.lsyn")
    (root / "packet.lsyn").write_text(source.replace("@length(size)", "@length(size + 1)"))
    run("samples", "packet.lsyn", "Packet", error="fixed big-endian")
    run(*wire, "header_zero", error="unknown sample")
    run("samples", "frame.lsyn", "Frame", error="public BinaryHeader")
    (root / "wide.lsyn").write_text("""module wide
@derive(BinaryHeader)
public struct Wide:
    value: UInt[64]
""")
    wide = run("samples", "wide.lsyn", "Wide", "header_max_value")
    assert "18446744073709551615" in wide
    (root / "wide_test.lsyn").write_text(wide)
    assert "1 passed" in run("test", "--both", "wide_test.lsyn")
