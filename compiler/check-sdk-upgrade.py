"""Exercise two trusted local SDKs without changing the user's selection."""
import argparse
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("previous", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--allow-same-version", action="store_true",
                        help="compare distinct development builds with the same version")
    args = parser.parse_args()
    old, new = (path.resolve(strict=True) for path in (args.previous, args.candidate))
    package = runpy.run_path(str(Path(__file__).with_name("package-sdk.py")))
    archives = old.is_file()
    if archives != new.is_file():
        parser.error("provide two SDK directories or two archives")

    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        home = root / "SDK selection"
        current = home / "current"
        env = dict(HOME=str(root), PATH=os.defpath)
        versions, manifests, binaries, targets = [], [], [], []
        inputs = [(b'{"level":"WARN","message":"example"}\n',
                   (0, b'{"debug":0,"info":0,"warn":1,"error":0}\n', b"")),
                  (b"x" * 8193, (2, b"", b"line 1: too long\n"))]
        apps = []
        checks = 0
        for index, source in enumerate((old, new, None, None)):
            if archives and source:
                package["install"](home, source)
            else:
                package["switch"](home, source)
            target = current.resolve(strict=True)
            name = package["sdk_name"](target)
            if source:
                if not archives and target != source:
                    raise RuntimeError(f"incorrect selection after step {index}")
                targets.append(target)
                versions.append(json.loads((target / "share" / name / "sdk.json").read_text())["version"])
                manifests.append(package["file_digest"](target / "manifest.json"))
                binaries.append(package["file_digest"](target / "bin" / name))
                if index == 1 and versions[0] == versions[1]:
                    if not args.allow_same_version:
                        parser.error("two different SDK versions are required")
                    if manifests[0] == manifests[1] or binaries[0] == binaries[1]:
                        parser.error("two distinct compiler builds are required")
            elif target != targets[index - 2]:
                raise RuntimeError(f"incorrect selection after step {index}")
            # Build the old pilot with both releases and the new pilot with
            # the candidate. Keep every executable through both rollbacks.
            for kit in (targets if index == 1 else [target]):
                app = root / f"summary-{len(apps)}"
                subprocess.run([current / "bin" / name, "build", "--blob-bytes", "8192",
                                package["pilot_source"](kit), app],
                               cwd=root, env=env, check=True, timeout=90)
                apps.append(app)
            if index == 3 and archives:
                # The absolute SDK paths and selection are now unavailable.
                home.rename(root / "detached")
            for app in apps:
                for data, expected in inputs:
                    p = subprocess.run([app], input=data, capture_output=True, timeout=10, cwd=root, env=env)
                    if (p.returncode, p.stdout, p.stderr) != expected:
                        raise AssertionError((index, app, p.returncode, p.stdout, p.stderr))
                    checks += 1
        print(json.dumps(dict(versions=versions, manifests=manifests, compilers=binaries,
                              archives=archives, builds=len(apps), checks=checks, rollbacks=2)))


if __name__ == "__main__":
    main()
