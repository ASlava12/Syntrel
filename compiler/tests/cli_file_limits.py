"""Per-call limits on whole-file reads, including task captures and global budgets."""
from pathlib import Path
import random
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

    random_access = root / "read_at.lsyn"
    random_access.write_text(r'''@entry
function main(args: List[Text]) -> Result[Unit, FileError]:
    val path = args[0]
    assert files.read_at(args[1], 0, 0) == Err(FileError.NotFound)
    assert files.read_at(args[2], 0, 1) == Err(FileError.NotRegular)
    assert files.read_at(path, 0, 0)? == b""
    assert files.read_at(path, ~0, ~0)? == b""
    assert files.read_at(path, 67108865, 1)? == b""
    assert files.read_at(path, 0, ~0) == Err(FileError.TooLarge)
    assert files.read_at(path, offset = 67108862, count = ~0)? == b"\x00\xffZ"
    assert files.read_at(path, 67108863, 1)? == b"\xff"
    return Ok(())
''')
    with large.open("r+b") as stream:
        stream.seek(-2, 2)
        stream.write(b"\xffZ")
    for budget in (3, 4):
        opts = ["--file-io-bytes", str(budget), "--blob-bytes", "1024"]
        app = root / "at"
        run(cli, "build", "-O2", *opts, random_access, app)
        for cmd in ([cli, "start", *opts, random_access], [cli, "start-jit", *opts, random_access], [app]):
            run(*cmd, large, root / "missing", root, error="E_LIMIT" if budget == 3 else None)

    # Compare complete byte sequences across multiple pread calls and EOF.
    rng = random.Random(590)
    sample = rng.randbytes(186783)
    blocks_path = root / "blocks"
    blocks_path.write_bytes(sample)
    unlimited = (1 << 64) - 1
    ranges = [(0, 0), (0, 65535), (16, 65536), (42, 65537), (1, 132000),
              (82500, unlimited), (unlimited, unlimited)]
    ranges += [(rng.randrange(len(sample) * 2), rng.randrange(75000)) for _ in range(32)]
    random_access.write_text(
        "@entry\nfunction main(args: List[Text]) -> Result[Unit]:\n" +
        "".join(f"    stdout.write_bytes(files.read_at(args[0], {a}, {n})?)?\n" for a, n in ranges) +
        "    return Ok(())\n")
    expected = b"".join(sample[a:a + n] for a, n in ranges)
    run(cli, "build", "-O2", random_access, app)
    for cmd in ([cli, "start", random_access], [cli, "start-jit", random_access], [app]):
        assert subprocess.check_output([*cmd, blocks_path], timeout=30) == expected

    # No individual Bytes may exceed 1 KiB. The logical file crosses many
    # scatter/gather batches and contains zeros, empty spans and aliased data.
    vector = root / "vector.lsyn"
    vector.write_text(r'''@entry
function main(args: List[Text]) -> Result[Unit, FileError]:
    val path = args[0]
    var blocks: List[Bytes] = []
    for i in range(0 as UInt[64], 80):
        blocks.append(b"")
        blocks.append(b"0123456789abcdef")
    if args[1] == "write":
        files.write_bytes(path, [], sync_data = true)?
        files.write_bytes(path, blocks)?
    elif args[1] == "append":
        assert files.append_bytes(path, blocks, 0)?
    elif args[1] == "replace":
        assert files.replace_bytes(path, blocks, 3, b"old")?
    else:
        files.write_bytes(path, [b"a", b"", b"b"], true)?
        assert not files.replace_bytes(path, [b"bad"], 2, b"xx")?
        assert files.append_bytes(path, [b"\x00", b"!", b""], 2, b"ab")?
        assert files.append_bytes(path, [], 4)?
    return Ok(())
''')
    for budget in (1279, 1280, 1283):
        opts = ["--file-io-bytes", str(budget), "--blob-bytes", "1024"]
        app = root / "vector"
        run(cli, "build", "-O2", *opts, vector, app)
        for cmd in ([cli, "start", *opts, vector], [cli, "start-jit", *opts, vector], [app]):
            for op in ("write", "append", "replace", "literal"):
                dest = root / f"dest-{op}"
                dest.unlink(missing_ok=True)
                if op == "replace":
                    dest.write_bytes(b"old")
                fail = op != "literal" and budget < (1283 if op == "replace" else 1280)
                run(*cmd, dest, op, error="E_LIMIT" if fail else None)
                if fail and op == "append":
                    assert not dest.exists()
                elif fail:
                    assert dest.read_bytes() == (b"old" if op == "replace" else b"")
                else:
                    assert dest.read_bytes() == (b"ab\0!" if op == "literal" else b"0123456789abcdef" * 80)

    # Keep an open handle to the previous generation. Cover extension, a
    # shorter replacement, exact overlap, changes around 4/64 KiB and empty
    # spans. A finite I/O budget must give identical results without cloning.
    patch = root / "patch.lsyn"
    patch.write_text(r'''@entry
function main(args: List[Text]) -> Result[Unit, FileError]:
    val data = files.read_bytes(args[1])?
    val parts = [data[:7], b"", data[7:65536], data[65536:]]
    if args[2] == "stale":
        assert not files.replace_bytes(args[0], parts, 131077, b"wrong")?
    else:
        assert files.replace_bytes(args[0], parts, 131077, b"HEAD")?
    return Ok(())
''')
    target, payload = root / "target", root / "payload"
    old = b"HEAD" + rng.randbytes(131073)
    changes = bytearray(old)
    for i in (0, 7, 4095, 4096, 65535, 65536, 65537, len(old) - 1):
        changes[i] ^= 0xff
    for budget in (None, 2 * len(old) + 4):
        options = [] if budget is None else ["--file-io-bytes", str(budget)]
        run(cli, "build", "-O2", *options, patch, app)
        for cmd in ([cli, "start", *options, patch], [cli, "start-jit", *options, patch], [app]):
            for value in (old, bytes(changes), old[:65536], old + rng.randbytes(150000), rng.randbytes(70001)):
                if budget and len(value) != len(old):
                    continue
                target.write_bytes(old)
                target.chmod(0o600)
                payload.write_bytes(value)
                with target.open("rb") as previous:
                    if not budget:
                        run(*cmd, target, payload, "stale")
                        assert target.read_bytes() == old
                    run(*cmd, target, payload, "apply")
                    assert previous.read() == old
                    assert target.read_bytes() == value
                    assert target.stat().st_mode & 0o077 == 0
                    assert not list(root.glob(".syntrel-write-*"))

    bad = root / "invalid.lsyn"
    for expr, code in (
        ("files.read_bytes(path, data = 1)", "E_ARGUMENT"),
        ("files.read_text(path, max_bytes = true)", "E_TYPE"),
        ("files.read_text(path, 1, 2)", "E_ARGUMENT"),
        ("files.read_bytes(path, max_bytes = 4)", "E_EFFECT"),
        ("files.read_at(path, 0, 2)", "E_EFFECT"),
        ("files.read_at(path, 0)", "E_ARGUMENT"),
        ("files.read_at(path, count = 2, offset = 1)", "E_ARGUMENT"),
        ("files.read_at(path, true, 1)", "E_TYPE"),
        ('files.write_bytes(path, ["oops"])', "E_TYPE"),
        ('files.append_bytes(path, [1], 0)', "E_TYPE"),
        ('files.replace_bytes(path, [b"ok"], 0, b"")', "E_EFFECT"),
    ):
        bad.write_text(f"function test(path: Text):\n    effects []\n    ignore {expr}\n")
        run(cli, "check", bad, error=code)
