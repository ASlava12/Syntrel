"""Registry compatibility checks must work offline, even without Git or OpenSSL."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
header = "new-lang-registry 1\n"
release = "tools 1.0.0 git+https://example.invalid/tools.git#" + "a" * 40
preview = release.replace("1.0.0", "2.0.0-rc.1+build.2").replace("a" * 40, "b" * 64)

with tempfile.TemporaryDirectory() as work:
    old = Path(work) / "old"
    new = Path(work) / "new"
    old.write_text(header + release)

    def verify(contents, message, status=1):
        new.write_text(contents)
        result = subprocess.run([cli, "check-registry", old, new], env={"PATH": "/no-programs"},
                                capture_output=True, text=True, timeout=5)
        assert result.returncode == status and message in result.stdout + result.stderr, result
        assert new.read_text() == contents and old.read_text() == header + release

    verify(header + preview + "\n# comment\n" + release, "new releases: 1", 0)
    verify(header + release + "\n", "new releases: 0", 0)
    verify(header + preview, "removed published release tools@1.0.0")
    verify(header + release.replace("example.invalid", "other.invalid"), "changed published release")
    verify(header + release + "\n" + release, "duplicate registry entry")
    verify(header + release.replace("1.0.0", "01.0.0"), "invalid or duplicate")
    verify(header + release.replace("https://", "file:///"), "invalid or duplicate")
    verify(header + release.replace("https://", "https://user@"), "E_FETCH")
    verify(header + release[:-1], "full lowercase commit")
    large = header + "#" * (4 * 1024 * 1024) + "\n" + release
    verify(large, "new releases: 0", 0)
    verify(large + "\n" + release, "duplicate registry entry")
    entries = "".join("\n" + release.replace("tools ", f"tools{i} ") for i in range(16384))
    verify(header + release + entries, "new releases: 16384", 0)
    verify("new-lang-registry 2\n", "unsupported registry")
