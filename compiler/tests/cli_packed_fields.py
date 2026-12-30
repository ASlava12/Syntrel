"""Cross-check packed BinaryHeader fields against independent MSB-first bytes."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile


def example(offset, width, rng):
    # Pad the record to whole bytes. No zero-width fields are allowed.
    widths = [n for n in (offset, width, (-offset - width) % 8) if n]
    size = sum(widths) // 8
    lines = ["@derive(BinaryHeader)", f"struct P{width}:"]
    lines += [f"    field{i}: UInt[{n}]" for i, n in enumerate(widths)]
    lines += ["@test", f"function example{width}():"]
    for i, data in enumerate((bytes(size), b"\xff" * size, rng.randbytes(size), rng.randbytes(size))):
        bits = "".join(f"{byte:08b}" for byte in data)
        values = []
        for n in widths:
            values.append(str(int(bits[:n], 2)))
            bits = bits[n:]
        raw = "".join(f"\\x{byte:02x}" for byte in data)
        lines += [
            f'    val expected{i} = P{width}({", ".join(values)})',
            f'    assert encode_P{width}(expected{i}) == Some(b"{raw}")',
            f'    assert scan_P{width}(b"{raw}", 0, {size}) == Ok(Some((expected{i}, {size})))',
        ]
    return "\n".join(lines) + "\n"


rng = random.Random(1115)
with tempfile.TemporaryDirectory() as work:
    for offset in range(8):
        for start in range(1, 65, 16):
            path = Path(work) / f"fields_{offset}_{start}.lsyn"
            path.write_text("".join(example(offset, n, rng) for n in range(start, start + 16)))
            for mode in ("--both", "--aot"):
                result = subprocess.check_output([sys.argv[1], "test", mode, path], timeout=60)
                assert b"16 passed, 0 failed" in result, (path, mode, result[-300:])
        print(f"offset {offset}: 64 widths passed", flush=True)
