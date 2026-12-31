"""Run with a native shell_capture binary or a CLI start/start-jit prefix."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as work:
    folder = Path(work) / "quoted & 100% space"
    folder.mkdir()
    (folder / "two words").write_bytes(b"abc")
    (folder / "other").write_bytes(b"def")
    script = ('type "two words" & type other 1>&2 & exit /b 7' if os.name == "nt"
              else 'cat "two words"; cat other >&2; exit 7')
    (folder / "bulk").write_bytes(b"x" * (8 * 1024 * 1024) + b"last-12-byte")
    bulk = "type bulk" if os.name == "nt" else "cat bulk"
    probe = 'echo %SYNTREL_SAMPLE%:%NEW_VALUE%' if os.name == 'nt' else 'echo "$SYNTREL_SAMPLE:$NEW_VALUE"'
    env = dict(os.environ, SYNTREL_SAMPLE="parent", NEW_VALUE="previous")
    result = subprocess.run([*sys.argv[1:], str(folder), script, bulk, probe], env=env, capture_output=True, timeout=30)
    assert (result.returncode, result.stdout, result.stderr) == (0, b"", b""), result
    print("Explicit shell, cwd, quoting, merged output, tail and timeout OK")
