"""An existing destination must never be replaced, even if it is empty."""
from pathlib import Path
import subprocess
import sys
import tempfile

app = Path(sys.argv[1]).resolve()
source = Path(__file__).parent / "fixtures/create_bytes.lsyn"
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    if len(sys.argv) > 2 and sys.argv[2] == "binary":
        commands = [[app]]
    else:
        binary = root / "create"
        subprocess.run([app, "build", source, binary], check=True, timeout=60)
        commands = [[app, "start", source], [app, "start-jit", source], [binary]]
    path = root / "имя файла"
    for cmd in commands:
        subprocess.run([*cmd, path, ""], check=True, timeout=20)
        assert subprocess.run([*cmd, path, "replace"], timeout=20).returncode == 3
        assert path.read_bytes() == b""
        path.unlink()
        values = ["one", "two"]
        jobs = [subprocess.Popen([*cmd, path, value]) for value in values]
        codes = [job.wait(timeout=30) for job in jobs]
        assert sorted(codes) == [0, 3], codes
        assert path.read_text() == values[codes.index(0)]
        path.unlink()
        if sys.platform != "win32":
            path.symlink_to(root / "absent")
            assert subprocess.run([*cmd, path, "data"], timeout=20).returncode == 3
            assert path.is_symlink() and not (root / "absent").exists()
            path.unlink()
        assert not list(root.glob(".syntrel*"))
    if len(commands) > 1:
        for mode in ("start", "start-jit"):
            result = subprocess.run([app, mode, "--file-io-bytes", "2", source, path, "abc"],
                                    capture_output=True, timeout=20)
            assert result.returncode and b"E_LIMIT" in result.stderr and not path.exists(), result
print("Exclusive creation checks passed")
