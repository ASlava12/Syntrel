"""Generate and replay ordinary Syntrel tests for HTTP/2, ARP and IPv4 wire layouts."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
examples = Path(__file__).resolve().parents[2] / "examples"
edge = examples / "edge/http/http2"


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
    # Invert the expression over UInt[64] without overflowing offset + 256.
    for expr, count, minimum, upper in (
        ("size + 1", 4, 0, 255),
        ("size * 3 - 10", 5, 4, 88),
        ("size - 18446744073709551615", 2, 2**64 - 1, None),
        ("size * 2 - 18446744073709551614", 3, 2**63 - 1, None),
    ):
        (root / "packet.lsyn").write_text(source.replace("@length(size)", f"@length({expr})"))
        tests = run("samples", "packet.lsyn", "Packet")
        assert tests.count("@test") == count and f"codec.Packet(0, {minimum}, data)" in tests
        if upper is not None:
            assert f"codec.Packet(0, {upper}, data)" in tests
        (root / "packet_test.lsyn").write_text(tests)
        assert f"{count} passed" in run("test", "--both", "packet_test.lsyn")
    (root / "packet.lsyn").write_text(source.replace("@length(size)", "@length(size + 257)"))
    run("samples", "packet.lsyn", "Packet", error="at most 256 bytes")
    for expr, count, last in (
        ("size + kind", 6, "255, 1"),
        ("size * 4 + kind * 2", 6, "128, 0"),
        ("size * 2 - kind * 3", 7, "255, 510"),
    ):
        (root / "packet.lsyn").write_text(source.replace("@length(size)", f"@length({expr})"))
        pair = run("samples", "packet.lsyn", "Packet")
        assert f"codec.Packet({last}, data)" in pair
        (root / "packet_test.lsyn").write_text(pair)
        assert f"{count} passed" in run("test", "--both", "packet_test.lsyn")
    # Two equal UInt[64] maxima cancel without materializing either length.
    pair = template.format(kind=64, width=64).replace("@length(size)", "@length(size - kind)")
    (root / "packet.lsyn").write_text(pair)
    extreme = run("samples", "packet.lsyn", "Packet", "length_max_kind")
    assert f"codec.Packet({2**64 - 1}, {2**64 - 1}, data)" in extreme and 'val data = b""' in extreme
    (root / "packet_test.lsyn").write_text(extreme)
    assert "1 passed" in run("test", "--both", "packet_test.lsyn")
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

    # ARP interleaves four addresses that share two length words.
    shutil.copy(examples / "protocol/standards/arp.lsyn", root)
    arp = ("samples", "arp.lsyn", "Packet")
    suite = run(*arp)
    assert suite.count("@test") == 9
    mixed = run(*arp, "payload_binary")
    assert mixed[mixed.index("@test"):] in suite
    assert r'b"\xa5\xa5\xa5\xa5\x03\x02\xa5\xa5"' in mixed
    assert "expected, 18" in mixed
    assert mixed.count("== None") == 8
    isolated = run(*arp, "payload_only_protocol_size")
    assert 'data0 = b""' in isolated and 'data2 = b""' in isolated
    assert r'data1 = b"\x66"' in isolated and r'data3 = b"\xb0"' in isolated
    (root / "addresses_test.lsyn").write_text(suite)
    (root / "isolated_test.lsyn").write_text(isolated)
    for backend in ("--both", "--aot"):
        assert "9 passed" in run("test", backend, "addresses_test.lsyn")
        assert "1 passed" in run("test", backend, "isolated_test.lsyn")
    # Swapping equal-length byte strings must fail even though the size is right.
    swapped = mixed.replace("data0 + data1 + data2", "data2 + data1 + data0")
    (root / "swapped_test.lsyn").write_text(swapped)
    result = subprocess.run([cli, "test", "--both", "swapped_test.lsyn"], cwd=root,
                            text=True, capture_output=True)
    assert result.returncode == 1 and "E_ASSERT" in result.stderr, result
    assert "codec.encode_Packet(expected)" in result.stderr, result

    # A nested prefix can supply a single packed length shared by both fields.
    (root / "pair.lsyn").write_text("""module pair
@derive(BinaryHeader)
public struct Prefix:
    flags: UInt[7]
    n: UInt[1]

@derive(BinaryHeader)
public struct Pair:
    meta: Prefix
    @length(meta.n)
    first: Bytes
    @length(meta.n)
    second: Bytes
""")
    pair = run("samples", "pair.lsyn", "Pair")
    assert pair.count("@test") == 3 and "payload_declared_max_n" in pair
    assert "codec.Pair(codec.Prefix(37, 1), data0, data1)" in pair
    (root / "pair_test.lsyn").write_text(pair)
    assert "3 passed" in run("test", "--both", "pair_test.lsyn")

    # Two formulas share n. A one-byte frame length further caps n at 65.
    (root / "shared.lsyn").write_text("""module shared
@derive(BinaryHeader)
public struct Image:
    @frame_length
    total: UInt[8]
    n: UInt[8]
    @length(n + 1)
    first: Bytes
    @length(n * 3 - 10)
    second: Bytes
""")
    shared = run("samples", "shared.lsyn", "Image")
    assert "codec.Image(9, 4, data0, data1)" in shared
    assert "codec.Image(253, 65, data0, data1)" in shared
    (root / "shared_test.lsyn").write_text(shared)
    assert "6 passed" in run("test", "--both", "shared_test.lsyn")

    shutil.copy(examples / "protocol/standards/ipv4.lsyn", root)
    ip = ("samples", "ipv4.lsyn", "Header")
    layout = run(*ip)
    for ihl, size in ((5, 20), (6, 24), (15, 60)):
        assert f"codec.Header(0, {ihl}, 0, {size}," in layout
        assert f"expected, {size}, 0" in layout
    assert "codec.Header(0, 5, 0, 19," in layout
    below = run(*ip, "length_below_ihl")
    assert "codec.Header(0, 4, 0, 20," in below and "HeaderReadError.InvalidSize" in below
    assert below[below.index("@test"):] in layout
    (root / "ip_test.lsyn").write_text(layout)
    (root / "below_test.lsyn").write_text(below)
    for backend in ("--both", "--aot"):
        assert "5 passed" in run("test", backend, "ip_test.lsyn")
        assert "1 passed" in run("test", backend, "below_test.lsyn")

    # Options belong inside the header constructor, payload outside it.
    packet = ("samples", "ipv4.lsyn", "Packet")
    suite = run(*packet)
    assert suite.count("@test") == 8
    assert "codec.Packet(codec.Header(0, 6, 0, 25," in suite
    assert "data0), data1)" in suite
    longest = run(*packet, "length_max_ihl")
    assert longest[longest.index("@test"):] in suite
    assert r'prefix = b"\x0f\x00\x01\x3c' in longest
    assert "codec.Header(0, 15, 0, 316," in longest and "expected, 316" in longest
    assert 'data0 + b"!"), data1)' in longest and "data0), data1[:255]" in longest
    short = run(*packet, "length_below_total_length")
    assert "codec.Header(0, 15, 0, 59," in short and "PacketReadError.InvalidSize" in short
    (root / "whole_test.lsyn").write_text(suite)
    (root / "short_test.lsyn").write_text(short)
    for backend in ("--both", "--aot"):
        assert "8 passed" in run("test", backend, "whole_test.lsyn")
        assert "1 passed" in run("test", backend, "short_test.lsyn")
    # An inconsistent nested total must never produce a plausible-looking suite.
    path = root / "ipv4.lsyn"
    path.write_text(path.read_text().replace("@length(ihl * 4 - 20)", "@length(ihl * 4 - 19)"))
    run(*packet, error="cannot reconcile nested @frame_length")
