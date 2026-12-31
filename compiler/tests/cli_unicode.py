"""Default folding and character classification in all process engines."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).parent / "fixtures/unicode_fold.lsyn"
with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "fold.exe"
    data = Path(work) / "input"
    data.write_bytes("ÄßΣЁ".encode() * 600)
    subprocess.run([cli, "build", source, app], check=True, timeout=60)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        assert subprocess.check_output(cmd, timeout=45) == b""
    assert subprocess.check_output([app, data], timeout=30) == "ässσё".encode() * 600
