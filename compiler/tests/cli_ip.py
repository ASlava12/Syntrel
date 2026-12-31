"""Cross-check std.ip numeric values and canonical spellings with Python."""
import ipaddress
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
rng = random.Random(769)
cases = {}


def add(raw):
    address = ipaddress.ip_address(raw)
    spelling = str(address)
    if address.version == 6 and address.ipv4_mapped is not None:
        spelling = "::ffff:" + str(address.ipv4_mapped)
    cases[raw] = f"{int(address)} {spelling}"


for sample in ["::", "::1", "ffff::", "2001:0:0:1:0:0:1:1", "1:2:3:0:5:6:7:8",
               "0:0:0:0:0:ffff:c000:201", "::ffff:192.0.2.1", "::192.0.2.1",
               "ffff:ffff:ffff:ffff:ffff:ffff:255.255.255.255", "0.0.0.0", "255.255.255.255"]:
    add(sample)
for tail in [0, 1, 9, 10, 99, 100, 101, 200, 255]:
    add("::ffff:" + ".".join([str(tail)] * 4))
add("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff")
for missing in range(1, 9):
    for left in range(9 - missing):
        add(":".join(["abcd"] * left) + "::" + ":".join(["f"] * (8 - missing - left)))
for i in range(64):
    words = [rng.randrange(65536) if rng.getrandbits(1) else 0 for _ in range(8)]
    addr = ipaddress.IPv6Address(":".join(f"{word:x}" for word in words))
    add(addr.exploded.upper())
    add(addr.compressed)
    add(str(ipaddress.IPv4Address(rng.getrandbits(32))))
for invalid in ["", ":", ":::", "::0:", "1::2::3", "0:0:0:0:0:0:0:0::", "1:2:3:4:5:6:7",
                "1:2:3:4:5:6:7:8:9", "1:2:3:4:5:6:7:1.2.3.4", "12345::", "abcg::",
                "1.2.3.4::", "::1.2.3.4:5", "[::1]", "fe80::1%1", "::ffff:256.0.0.1",
                "::ffff:1.02.3.4", "::ffff:1.2.3.", "1.2.3.4.5", "+1.2.3.4", "00.1.2.3",
                "1::2:3:4:5:6:192.0.2.1", "1:2:3:4:5:6:7:", ":1:2:3:4:5:6:7",
                "::ffff:0.0.0.0:", "1:::2", "1:2:3:4:5:6::7:8", "1.2.3.4.", "1.2.3", "1..2.3", "1.2.3.256", " ::1", "::1/64"]:
    cases[invalid] = "-"

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "addresses.lsyn"
    app = Path(work) / "addresses"
    src.write_text('''from std import ip

function inspect(raw: Bytes) -> Text:
    val frame = b"1:" + raw + b":2"
    val inner = borrow frame[2:frame.byte_length() - 2]
    val four = ip.parse_ipv4_range(inner)
    val six = ip.parse_ipv6_range(inner)
    assert four == ip.parse_ipv4(raw)
    assert six == ip.parse_ipv6(raw)
    if case Some(v4) = four:
        return f"{v4} {ip.format_ipv4(v4)}"
    if case Some(v6) = six:
        val text = ip.format_ipv6(v6)
        assert ip.format_ipv6_host(v6) == "[" + text + "]"
        return f"{v6} {text}"
    return "-"

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    for arg in args:
        stdout.write_line(inspect(arg.encode_utf8()))?
    return Ok(ExitStatus(0))
''')
    subprocess.run([cli, "build", "-O2", src, app], check=True)
    for command in [[cli, "start", src], [cli, "start-jit", src], [app]]:
        result = subprocess.check_output([*command, *cases], text=True).splitlines()
        assert len(result) == len(cases), (command, len(result))
        for (raw, expected), actual in zip(cases.items(), result):
            assert actual == expected, (command, raw, expected, actual)
    print(len(cases), "IP cases passed in all three modes")

    # Cover the full call graph, including both sides of :: and a dotted tail.
    src.write_text("""from std import ip
function probe(borrow view: Bytes[:]) -> Bool:
    return ip.parse_ipv4_range(view).is_some() or ip.parse_ipv6_range(view).is_some()

val inner = borrow b"[::ffff:192.0.2.1]"[1:17]
assert probe(inner)
""")
    for guard in ("--no-blob-copy", "--no-list-buffer"):
        subprocess.run([cli, "check", guard, "probe", src], check=True)

    # Only the rendered characters should be materialized, including brackets.
    src.write_text("""from std import ip
val endpoint = b"[::ffff:192.0.2.1]"
val inner = borrow endpoint[1:17]
if case Some(address) = ip.parse_ipv6_range(inner):
    assert ip.format_ipv6_host(address) == "[::ffff:192.0.2.1]"
else:
    assert false
""")
    subprocess.run([cli, "build", "--data-cost", src, app], check=True)
    for command in [[cli, "start", "--data-cost", src], [cli, "start-jit", "--data-cost", src], [app]]:
        report = subprocess.run(command, check=True, capture_output=True, text=True).stderr
        assert "Bytes from array (output) | 18 bytes | calls 1" in report, report
        assert "list work: 0" in report and ", Int 0" in report, report
        if "measured Text/Bytes" in report:
            assert "sites 1 | copied 18 bytes" in report, report
