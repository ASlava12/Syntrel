"""Build two independent native SDKs and compare the verified packages."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--llvm-config", default="llvm-config")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "clang++" if sys.platform == "darwin" else "c++"))
    parser.add_argument("--lld", type=Path, help="include this ld64.lld and its libraries in both SDKs")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if sys.platform not in ("darwin", "linux"):
        parser.error("expected macOS or Linux")
    if args.lld and sys.platform != "darwin":
        parser.error("--lld selects the macOS linker only")
    source = Path(__file__).resolve().parents[1]
    package = source / "compiler/package-sdk.py"
    llvm = subprocess.check_output([args.llvm_config, "--cmakedir"], text=True).strip()
    version = subprocess.check_output([args.llvm_config, "--version"], text=True).strip()

    options = [f"-DLANG_SESSION_LLD={args.lld.absolute()}"] if args.lld else []

    def build(root):
        tree, sdk = root / "build", root / "sdk"
        subprocess.run(["cmake", "-S", source, "-B", tree, "-DCMAKE_BUILD_TYPE=Release",
                        f"-DCMAKE_CXX_COMPILER={args.cxx}", f"-DLLVM_DIR={llvm}",
                        f"-DLANG_REQUIRE_LLVM_VERSION={version}", *options], check=True)
        subprocess.run(["cmake", "--build", tree, "--target", "syntrel-sdk",
                        "--parallel", str(args.jobs)], check=True)
        subprocess.run([sys.executable, package, "--build", tree, sdk], check=True)
        subprocess.run([sys.executable, package, "--verify", sdk], check=True)
        return (sdk / "manifest.json").read_bytes()

    with tempfile.TemporaryDirectory(prefix="syntrel-repro-") as work:
        first = build(Path(work) / "a")
        second = build(Path(work) / "second build")
        left, right = (json.loads(data)["files"] for data in (first, second))
        if args.lld and "libexec/syntrel/ld64.lld" not in left:
            raise SystemExit("Requested linker was not packaged")
        if first != second:
            for name in sorted(left.keys() | right.keys()):
                if left.get(name) != right.get(name):
                    print(name, left.get(name), right.get(name), file=sys.stderr)
            raise SystemExit("SDK manifests differ")
        tests = runpy.run_path(str(source / "compiler/tests/cli_sdk.py"))
        tests["archive_roundtrip"](Path(work) / "second build" / "sdk")
        print(json.dumps(dict(llvm=version, files=len(left), bytes=sum(f["bytes"] for f in left.values()),
                              manifest_sha256=hashlib.sha256(first).hexdigest())))


if __name__ == "__main__":
    main()
