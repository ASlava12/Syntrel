"""Cross-check runtime decimal conversion, arithmetic and packed IEEE output."""
import struct
import subprocess
import sys


def run(command):
    # Input, rounded Float32 and Float64, square root, scaled value, decimal output.
    cases = [
        ("9", "2.5", 9, 2.5, 3, 1.75, "9.0 2.5"),
        ("-0", "-0", -0.0, -0.0, 0, 0.5, "-0.0 -0.0"),
        ("1e-45", "5e-324", 2**-149, 2**-1074, 2**-74.5, 0.5, "1e-45 5e-324"),
        ("16777217", "9007199254740993", 2**24, 2**53, 4096, 2**52, "16777216.0 9007199254740992.0"),
        ("inf", "-inf", float("inf"), float("-inf"), float("inf"), float("-inf"), "inf -inf"),
    ]
    for left, right, small, large, root, scaled, text in cases:
        p = subprocess.run([*command, left, right], capture_output=True, timeout=20)
        expected = struct.pack(">fdfd", small, large, root, scaled) + (text + "\n").encode()
        assert (p.returncode, p.stdout, p.stderr) == (0, expected, b""), (p, expected)
    for left, right, status in [("1e39", "0", 3), ("0", "1e309", 4), ("0", "bad", 4)]:
        p = subprocess.run([*command, left, right], capture_output=True, timeout=20)
        assert (p.returncode, p.stdout, p.stderr) == (status, b"", b""), p


if __name__ == "__main__":
    run(sys.argv[1:])
    print("Float32/64 arithmetic, text and IEEE bytes OK")
