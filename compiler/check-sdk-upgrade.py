"""Exercise two trusted local SDKs without changing the user's selection."""
import argparse
import json
from pathlib import Path
import runpy
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("previous", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    old, new = (path.resolve(strict=True) for path in (args.previous, args.candidate))
    package = runpy.run_path(str(Path(__file__).with_name("package-sdk.py")))
    for path in (old, new):
        package["verify"](path)

    def metadata(path):
        return json.loads((path / "share/new-lang/sdk.json").read_text())

    versions = [metadata(path)["version"] for path in (old, new)]
    if versions[0] == versions[1]:
        parser.error("two different SDK versions are required")
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        home = root / "SDK selection"
        current = home / "current"
        inputs = [(b'{"level":"WARN","message":"example"}\n',
                   (0, b'{"debug":0,"info":0,"warn":1,"error":0}\n', b"")),
                  (b"x" * 8193, (2, b"", b"line 1: too long\n"))]
        apps = []
        checks = 0
        for index, target in enumerate((old, new, old, new)):
            package["switch"](home, target if index < 2 else None)
            if current.resolve() != target:
                raise RuntimeError(f"incorrect selection after step {index}")
            # Build the old pilot with both releases and the new pilot with
            # the candidate. Keep every executable through both rollbacks.
            for kit in ([old, new] if index == 1 else [target]):
                app = root / f"summary-{len(apps)}"
                subprocess.run([current / "bin/new-lang", "build",
                                kit / "share/new-lang/examples/log_summary.lang", app],
                               cwd=root, check=True, timeout=90)
                apps.append(app)
            for app in apps:
                for data, expected in inputs:
                    p = subprocess.run([app], input=data, capture_output=True, timeout=10, cwd=root)
                    if (p.returncode, p.stdout, p.stderr) != expected:
                        raise AssertionError((index, app, p.returncode, p.stdout, p.stderr))
                    checks += 1
        print(json.dumps(dict(versions=versions, builds=len(apps), checks=checks, rollbacks=2)))


if __name__ == "__main__":
    main()
