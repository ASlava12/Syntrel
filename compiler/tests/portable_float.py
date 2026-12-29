"""Cross-check runtime decimal conversion, arithmetic and packed IEEE output."""
import struct
import subprocess
import sys
import tempfile


def execute(command):
    # Wine services may retain inherited pipe handles after the program exits.
    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        p = subprocess.run(command, stdout=out, stderr=err, timeout=60)
        out.seek(0)
        err.seek(0)
        p.stdout, p.stderr = out.read(), err.read()
        return p


def run(command):
    # Input, rounded Float32 and Float64, square root, scaled value, decimal output.
    cases = [
        ("9", "2.5", 9, 2.5, 3, 1.75, "9.0 2.5"),
        ("0.25", "0.1", 0.25, 0.1, 0.5, 0.55, "0.25 0.1"),
        ("-0", "-0", -0.0, -0.0, 0, 0.5, "-0.0 -0.0"),
        ("1e-45", "5e-324", 2**-149, 2**-1074, 2**-74.5, 0.5, "1e-45 5e-324"),
        ("16777217", "9007199254740993", 2**24, 2**53, 4096, 2**52, "16777216.0 9007199254740992.0"),
        ("inf", "-inf", float("inf"), float("-inf"), float("inf"), float("-inf"), "inf -inf"),
    ]
    for left, right, small, large, root, scaled, text in cases:
        p = execute([*command, left, right])
        expected = struct.pack(">fdfd", small, large, root, scaled) + (text + "\n").encode()
        assert (p.returncode, p.stdout, p.stderr) == (0, expected, b""), (p, expected)
    for left, right, status in [("1e39", "0", 3), ("0", "1e309", 4), ("0", "bad", 4)]:
        p = execute([*command, left, right])
        assert (p.returncode, p.stdout, p.stderr) == (status, b"", b""), p


if __name__ == "__main__":
    run(sys.argv[1:])
    print("Float32/64 arithmetic, text and IEEE bytes OK")
