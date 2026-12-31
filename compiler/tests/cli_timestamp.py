"""Explicit offsets and Gregorian date boundaries in all three engines."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).parent / "fixtures/zoned_timestamp.lsyn"
with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "stamp.exe"
    subprocess.run([cli, "build", source, app], check=True, timeout=60)
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        subprocess.run(cmd, check=True, timeout=45)
