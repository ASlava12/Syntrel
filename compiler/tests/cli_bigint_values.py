"""Cross-check wide Int literals, arguments and decimal rendering with Python."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
if hasattr(sys, "set_int_max_str_digits"):
    sys.set_int_max_str_digits(100000)


def run(*cmd, error=None):
    p = subprocess.run(cmd, capture_output=True, timeout=60)
    if p.returncode != int(error is not None) or (error and error not in p.stderr):
        raise AssertionError((cmd[:2], p.returncode, p.stderr[:1000]))
    return p.stdout


with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "numbers.lsyn"
    app = Path(work) / "numbers"
    rng = random.Random(338)
    widths = (1023, 1024, 1025, 2047, 2048, 2049, 4095, 4096, 4097, 65535, 65536, 65537, 131073)
    numbers = [(1 << n) + rng.getrandbits(n) for n in widths]
    numbers.extend((1 << 65536, -(1 << 65536), 10**20000-1, 10**20000, 10**20000+1))
    numbers.extend(-v for v in numbers[:len(widths)])
    expected = "".join(f"{n}\n" for n in numbers).encode()
    source.write_text("".join(f'console.write_line(f"{{{hex(n)}}}")?\n' for n in numbers))
    run(cli, "build", source, app)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        out = run(*cmd)
        assert out == expected, (cmd, len(out), len(expected))
    run(cli, "start-jit", "--blob-bytes", "4096", source, error=b"Text/Bytes value exceeds byte budget")

    source.write_text("function echo(n: Int) -> Int:\n    return n\n")
    number = numbers[12]
    for mode in ("run", "jit"):
        for spelling in (str(number), hex(number), oct(-number), bin(numbers[10])):
            out = run(cli, mode, source, "echo", spelling)
            assert out == f"{int(spelling, 0)}\n".encode()

    if "--million" in sys.argv:
        digits = "9876543210" * 100000
        source.write_text('val amount = ' + digits + '\nconsole.write_line(f"{amount}")?\n')
        run(cli, "build", source, app)
        for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
            assert run(*cmd) == (digits + "\n").encode()

    if "--radices" in sys.argv:
        # Probe both sides of the parser switch and partial high words.
        sizes = [*range(255, 262), *range(270, 277), 319, 320, 321]
        sizes += [base + delta for base in (512, 1024, 4096, 16384) for delta in (-1, 0, 1)]
        for spec, radix in (("b", 2), ("o", 8), ("d", 10), ("x", 16)):
            rng = random.Random(338)
            cases = []
            for size in sizes:
                start, end = radix ** (size-1), radix ** size
                for magnitude in (start, end-1, rng.randrange(start, end)):
                    for value in (magnitude, -magnitude):
                        cases.append((format(value, "#_" + spec), str(value)))
            source.write_text("".join(f'console.write_line(f"{{{s}}}")?\n' for s, _ in cases))
            expected = "".join(n + "\n" for _, n in cases).encode()
            run(cli, "build", source, app)
            for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
                assert run(*cmd) == expected
