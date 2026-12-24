"""Test a Linux SDK and a standalone pilot in separate local Docker images."""
import argparse
from contextlib import contextmanager
import io
import json
import posixpath
from pathlib import Path
import runpy
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent / "tests"))
from log_corpus import corpus
from log_reference import summarize


@contextmanager
def machine(image, directory=None):
    # Only the kit or the application crosses the boundary. Neither image
    # sees the build tree, a compiler cache or a network during this test.
    volumes = [] if directory is None else [
        "--mount", f"type=bind,src={directory},dst=/opt/New Lang SDK,readonly"]
    cid = subprocess.check_output([
        "docker", "run", "--pull=never", "--rm", "-d", "--network=none",
        "--read-only", "--tmpfs", "/tmp:exec,mode=1777", "--user", "1000:1000",
        "--workdir", "/tmp", *volumes,
        image, "sleep", "1800"], text=True, timeout=60).strip()
    try:
        def run(*cmd, data=b"", expected=None):
            p = subprocess.run(["docker", "exec", "-i", cid, *cmd], input=data,
                               capture_output=True, timeout=90)
            if expected is not None:
                if (p.returncode, p.stdout, p.stderr) != expected:
                    raise AssertionError((cmd, expected, p.returncode, p.stdout[:500], p.stderr[:500]))
            elif p.returncode:
                raise RuntimeError((cmd, p.returncode, p.stderr[:1000]))
            return p.stdout

        run("sh", "-ec", "test ! -e /src; if command -v llvm-config; then exit 1; fi")
        if b"libllvm" in run("ldconfig", "-p").lower():
            raise AssertionError("image already contains LLVM")
        yield run
    finally:
        subprocess.run(["docker", "stop", "-t", "1", cid], check=True, stdout=subprocess.DEVNULL, timeout=30)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path)
    parser.add_argument("--developer-image", required=True, help="local image with g++ but no LLVM")
    parser.add_argument("--runtime-image", default="ubuntu:26.04", help="local image without a compiler")
    parser.add_argument("--save-app", type=Path, help="keep the verified pilot at a new path")
    args = parser.parse_args()
    sdk = args.sdk.resolve(strict=True)
    package = runpy.run_path(str(Path(__file__).with_name("package-sdk.py")))
    package["verify"](sdk)
    info = json.loads((sdk / "share/new-lang/sdk.json").read_text())
    if info["system"] != "Linux":
        parser.error("expected a Linux SDK")
    point = "/opt/New Lang SDK"
    cli = point + "/bin/new-lang"
    source = point + "/share/new-lang/examples/log_summary.lang"
    sample = b'{"level":"INFO","message":"example"}\n'
    expected = summarize(io.BytesIO(sample))
    with machine(args.developer_image, sdk) as run:
        run("sh", "-ec", "command -v g++")
        version = run(cli, "--version").decode().strip()
        if version != f'LLVM headers: {info["llvm"]}; LLVM runtime: {info["llvm"]}':
            raise AssertionError(version)
        manifest = json.loads((sdk / "manifest.json").read_text())
        if manifest["format"] == 2:
            report = json.loads(run(cli, "--version", "--json"))
            if report != {"release": manifest["release"], "llvm_runtime": info["llvm"]}:
                raise AssertionError("deployed compiler differs from SDK manifest")
            print("SDK", info["version"], "manifest", manifest["format"])
        links = run("ldd", cli).decode()
        resolved = {}
        for line in links.splitlines():
            name, sep, path = line.strip().partition(" => ")
            if sep:
                resolved[name] = posixpath.normpath(path.rsplit(" (0x", 1)[0])
        for item in info["host_packages"].values():
            for name in item["libraries"]:
                if resolved.get(name) != f"{point}/{info['host_libraries']}/{name}":
                    raise AssertionError((name, links))
        for mode in ("start", "start-jit"):
            run(cli, mode, source, data=sample, expected=expected)
        run(cli, "build", "--steps", "100000000", source, "/tmp/summary")
        run("/tmp/summary", data=sample, expected=expected)
        app = run("cat", "/tmp/summary")
        print(version, flush=True)
    with machine(args.runtime_image) as run:
        run("sh", "-ec", f'test ! -e "{point}"; for tool in g++ cc clang new-lang; do '
                         'if command -v "$tool"; then exit 1; fi; done')
        run("sh", "-ec", "cat > summary && chmod +x summary", data=app)
        links = run("ldd", "/tmp/summary").decode()
        if "not found" in links or "libLLVM" in links or point in links:
            raise AssertionError(links)
        for i, data in enumerate(corpus(), 1):
            expected = summarize(io.BytesIO(data))
            run("/tmp/summary", data=data, expected=expected)
            run("sh", "-ec", "cat > /tmp/input.jsonl", data=data)
            run("/tmp/summary", "/tmp/input.jsonl", expected=expected)
        print(f"{i} datasets x 2 sources, {len(app)} executable bytes")
        print(links)
    if args.save_app:
        with args.save_app.open("xb") as target:
            target.write(app)
        args.save_app.chmod(0o755)


if __name__ == "__main__":
    main()
