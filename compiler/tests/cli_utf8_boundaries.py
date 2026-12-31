"""UTF-8 scalar boundaries and partial buffers in all three engines."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).parent / "fixtures/utf8_boundaries.lsyn"
with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "boundaries.exe"
    subprocess.run([cli, "build", source, app], check=True, timeout=60)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        subprocess.run(cmd, check=True, timeout=45)
