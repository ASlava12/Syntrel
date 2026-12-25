"""Per-call limits on whole-file reads, including task captures and global budgets."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).parent / "fixtures/file_limits.lsyn"


def run(*cmd, error=None):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=40)
    assert p.returncode == int(error is not None), (cmd, p)
    if error:
        assert error in p.stderr, p
    else:
        assert not p.stderr, p


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    text = root / "текст"
    text.write_bytes("💡".encode())
    invalid = root / "broken"
    invalid.write_bytes(b"ab\xff\0c")
    empty = root / "empty"
    empty.touch()
    large = root / "sparse"
    with large.open("wb") as stream:
        stream.truncate(67108865)
    blocks = [root / str(n) for n in range(8190, 8195)]
    for block in blocks:
        block.write_bytes(b"a" * (int(block.name) - 4) + "💡".encode())
    for budget in (13, 3, 134217728):
        options = ["--file-io-bytes", str(budget)]
        if budget == 134217728:
            options += ["--blob-bytes", "67108864"]
        commands = [[cli, mode, *options, source] for mode in ("start", "start-jit")]
        for level in ("-O0", "-O2"):
            app = root / level
            run(cli, "build", level, *options, source, app)
            commands.append([app])
        bundle = root / f"bundle-{budget}"
        run(cli, "build-bundle", *options, bundle, f"limits={source}")
        commands.append([bundle / "run", "limits"])
        for cmd in commands:
            if budget == 13:
                # Preflight rejects cost no bytes. Two exact reads and a
                # malformed text read consume the entire 4 + 4 + 5 allowance.
                run(*cmd, text, invalid, empty)
            elif budget == 3:
                run(*cmd, text, error="E_LIMIT")
            else:
                run(*cmd, text)
                run(*cmd, text, "tasks")
                run(*cmd, *blocks)
                run(*cmd, large, error="FileError.TooLarge")
                run(*cmd, root / "absent", error="FileError.NotFound")
                if sys.platform == "linux" and Path("/proc/self/cmdline").is_file():
                    # procfs reports st_size=0. The loop must enforce the
                    # limit even if fstat cannot predict the final length.
                    run(*cmd, "/proc/self/cmdline", "probe", "size", "unknown", error="FileError.TooLarge")

    bad = root / "invalid.lsyn"
    for expr, code in (
        ("files.read_bytes(path, data = 1)", "E_ARGUMENT"),
        ("files.read_text(path, max_bytes = true)", "E_TYPE"),
        ("files.read_text(path, 1, 2)", "E_ARGUMENT"),
        ("files.read_bytes(path, max_bytes = 4)", "E_EFFECT"),
    ):
        bad.write_text(f"function test(path: Text):\n    effects []\n    ignore {expr}\n")
        run(cli, "check", bad, error=code)
