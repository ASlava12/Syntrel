"""Conditional removal on regular files, link refusal and I/O limits."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

fixture = Path(__file__).parent / "fixtures/remove_if.lsyn"
app = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    if len(sys.argv) > 2 and sys.argv[2] == "binary":
        commands = [[app]]
    else:
        commands = [[app, mode, fixture] for mode in ("start", "start-jit")]
        for level in ("-O0", "-O2"):
            binary = root / (level + ".exe")
            subprocess.run([app, "build", level, fixture, binary], check=True, timeout=60)
            commands.append([binary])
    original = b"abc\0def"
    path = root / "test file"
    for cmd in commands:
        subprocess.run([*cmd, path, "refuse"], check=True, timeout=10)
        subprocess.run([*cmd, root, "refuse"], check=True, timeout=10)
        assert not path.exists()
        path.write_bytes(original)
        link = root / "link"
        os.link(path, link)
        subprocess.run([*cmd, path, "refuse"], check=True, timeout=10)
        assert link.read_bytes() == path.read_bytes() == original
        link.unlink()
        if os.name != "nt":
            link.symlink_to(path)
            subprocess.run([*cmd, link, "refuse"], check=True, timeout=10)
            assert link.is_symlink() and path.read_bytes() == original
            link.unlink()
        subprocess.run([*cmd, path, "check"], check=True, timeout=10)
        assert not path.exists()
        path.touch()
        subprocess.run([*cmd, path, "empty"], check=True, timeout=10)
        assert not path.exists()
    if len(commands) > 1:
        path.write_bytes(original)
        for mode in ("start", "start-jit"):
            p = subprocess.run([app, mode, "--file-io-bytes", "20", fixture, path, "check"],
                               capture_output=True, timeout=15)
            assert p.returncode and b"E_LIMIT" in p.stderr and path.read_bytes() == original, p
print("Conditional removal checks passed")
