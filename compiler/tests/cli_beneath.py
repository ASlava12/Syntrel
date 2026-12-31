"""Check bounded no-follow reads in a temporary tree."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

source = Path(__file__).parent / "fixtures/read_beneath.lsyn"
with tempfile.TemporaryDirectory() as work:
    base = Path(work).resolve()
    root = base / "folder space"
    (root / "sub").mkdir(parents=True)
    (root / "sub/data").write_bytes(b"ok\0!")
    (root / "empty").touch()
    (base / "outside").write_bytes(b"hidden")
    if os.name == "nt":
        subprocess.run(["cmd", "/d", "/c", "mklink", "/J", root / "jump", root / "sub"],
                       check=True, capture_output=True)
    else:
        (root / "link").symlink_to(base / "outside")
        (root / "jump").symlink_to(root / "sub", target_is_directory=True)
    cli = Path(sys.argv[1]).resolve()
    if len(sys.argv) > 2:
        commands = [[cli, root]]
    else:
        app = base / "reader.exe"
        subprocess.run([cli, "build", source, app], check=True, timeout=90)
        commands = [[cli, "start", source, root], [cli, "start-jit", source, root], [app, root]]
    for command in commands:
        subprocess.run(command, check=True, timeout=30)
    print("read_beneath checks passed")
