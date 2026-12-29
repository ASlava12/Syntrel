"""Cross-build thin and universal macOS processes and verify both slices."""
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile


def run(*args):
    return subprocess.check_output(args, timeout=150, text=True)


def verify(path, expected):
    assert set(run("lipo", "-archs", path).split()) == set(expected)
    run("codesign", "--verify", "--all-architectures", path)
    for arch in expected:
        commands = run("otool", "-arch", arch, "-l", path).splitlines()
        assert "minos 11.0" in [s.strip() for s in commands]
        assert "sectname __lang_stack" in [s.strip() for s in commands]


cli = sys.argv[1]
here = Path(__file__).resolve().parent
examples = here.parents[1] / "examples"
with tempfile.TemporaryDirectory(prefix="Syntrel macOS ") as d:
    work = Path(d)
    source = work / "exit.lsyn"
    source.write_text("@entry\nfunction main() -> ExitStatus:\n    return ExitStatus(42)\n")
    output = work / "test app"
    for profile, arch in [("macos-arm64", "arm64"), ("macos-x64", "x86_64")]:
        run(cli, "build", "--target", profile, source, output)
        verify(output, [arch])
        if platform.machine() == arch:
            assert subprocess.run([output], timeout=10).returncode == 42

    build = [cli, "build", "--target", "macos-universal"]
    run(*build, "--output-timeout-ms", "2000", examples / "working/average_cli.lsyn", output)
    verify(output, ["arm64", "x86_64"])
    assert run(output, "12.5", "3.5") == "Average: 8.0\n"
    original = output.read_bytes()
    failed = subprocess.run([*build, source, output], capture_output=True,
                            env={**os.environ, "SDKROOT": str(work / "missing")}, timeout=30)
    assert failed.returncode and b"E_TOOLCHAIN" in failed.stderr, failed
    assert output.read_bytes() == original and not list(work.glob(".syntrel-link*"))

    run(*build, "--wall-ms", "30000", here / "fixtures/process_defaults.lsyn", output)
    verify(output, ["arm64", "x86_64"])
    assert run(output) == ""
