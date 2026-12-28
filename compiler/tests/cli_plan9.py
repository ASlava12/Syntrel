"""Cross-build Plan 9 fixtures with clang and ld.lld. Optionally run with Unicorn."""
import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile


def check(cli, directory):
    targets = subprocess.check_output([cli, "targets"], text=True).splitlines()
    profiles = {row.split("\t")[0] for row in targets if row.startswith("plan9-")}
    assert {"plan9-386", "plan9-x64"} <= profiles
    source = directory / "sample.lsyn"
    for profile in sorted(profiles):
        magic = {"plan9-386": 0x1eb, "plan9-x64": 0x8a97, "plan9-arm": 0x647}[profile]
        wide = profile == "plan9-x64"
        start = 0x200028 if wide else 0x1020
        for opt in ["-O0", "-O2"]:
            for name, result, body, expected in [
                ("unit", "", "return", ""),
                ("zero", " -> ExitStatus", "return ExitStatus(0)", ""),
                ("max", " -> ExitStatus", "return ExitStatus(255)", "255"),
                ("overflow", " -> ExitStatus", "var n: UInt[8] = 255\n    n += 1\n    return ExitStatus(n)", "overflow"),
                ("loop", " -> ExitStatus", LOOP, "42"),
                ("steps", " -> ExitStatus", LOOP, "step limit"),
            ]:
                source.write_text(f"@entry\nfunction main(){result}:\n    {body}\n")
                exe = directory / f"{profile}{opt}-{name}"
                args = ["--steps", "1"] if name == "steps" else []
                subprocess.run([cli, "build", "--target", profile, opt, *args, source, exe], check=True)
                image = exe.read_bytes()
                assert os.access(exe, os.X_OK)
                size = len(image) - (40 if wide else 32)
                assert size > 0
                assert struct.unpack_from(">8I", image) == (magic, size, 0, 0, 0, start, 0, 0)
                if wide:
                    assert struct.unpack_from(">Q", image, 32)[0] == start
                yield exe, expected
        for args in [["--wall-ms", "1"], ["--trace"], ["--output-timeout-ms", "1"]]:
            failed = subprocess.run([cli, "build", "--target", profile, *args, source, exe], capture_output=True)
            assert failed.returncode and b"E_TARGET" in failed.stderr, failed
            assert exe.read_bytes() == image
        missing = subprocess.run([os.path.abspath(cli), "build", "--target", profile, source, exe],
                                 env={**os.environ, "PATH": str(directory)}, capture_output=True)
        assert missing.returncode and b"E_TOOLCHAIN" in missing.stderr, missing
        assert exe.read_bytes() == image


LOOP = """var n: UInt[8] = 0
    while n < 42:
        n += 1
    return ExitStatus(n)"""


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("syntrel")
    parser.add_argument("--emulate", action="store_true")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp) / "Plan 9"
        directory.mkdir()
        if args.out:
            args.out.mkdir(parents=True, exist_ok=True)
        for exe, expected in check(args.syntrel, directory):
            if args.emulate:
                from plan9_execution import run
                assert run(exe.read_bytes()) == expected, exe
            if args.out:
                shutil.copy(exe, args.out)
            print(exe.name, repr(expected))
