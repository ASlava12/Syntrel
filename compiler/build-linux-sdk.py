"""Build, archive and exercise a Linux release in three local Docker images."""
import argparse
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import shutil
import tempfile


def stage_release(sdk, stage, package, developer_image, runtime_image, previous=None):
    here = Path(__file__).resolve().parent
    package["verify"](sdk)
    manifest = json.loads((sdk / "manifest.json").read_text())
    if manifest["format"] != 2 or manifest["release"]["system"] != "Linux":
        raise ValueError("expected Linux release manifest format 2")
    release = manifest["release"]
    suffix = f"linux-{release['processor']}-{release['version']}"
    archive = stage / f"syntrel-sdk-{suffix}.tar.gz"
    app = stage / f"log-summary-{suffix}"
    package["archive_sdk"](sdk, archive)
    # Test the exported bytes without mounting the build tree.
    installer = stage / "package-sdk.py"
    shutil.copyfile(here / "package-sdk.py", installer)
    subprocess.run([sys.executable, here / "check-linux-sdk.py", archive, "--tutorial",
                    "--developer-image", developer_image, "--runtime-image", runtime_image,
                    "--save-app", app, *(["--previous-sdk", previous] if previous else [])], check=True)
    sdk.rename(stage / "syntrel-sdk")
    (stage / "SHA256SUMS").write_text("".join(
        f"{package['file_digest'](path)}  {path.name}\n" for path in (archive, installer, app)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--builder-image", required=True)
    parser.add_argument("--developer-image", required=True)
    parser.add_argument("--runtime-image", default="ubuntu:26.04")
    parser.add_argument("--previous-sdk", type=Path, help="also check a trusted older SDK directory or archive and rollback")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("destination", type=Path, help="new directory for the tested release")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if os.path.lexists(args.destination):
        parser.error("destination already exists")
    here = Path(__file__).resolve().parent
    package = runpy.run_path(str(here / "package-sdk.py"))
    for image in (args.builder_image, args.developer_image, args.runtime_image):
        subprocess.run(["docker", "image", "inspect", image], check=True, stdout=subprocess.DEVNULL)
    mounts = ["--mount", f"type=bind,src={here.parent},dst=/src,readonly"]
    previous = args.previous_sdk.resolve(strict=True) if args.previous_sdk else None
    with tempfile.TemporaryDirectory(dir=args.destination.parent.resolve()) as tmp:
        work = Path(tmp)
        stage = work / "staging"
        stage.mkdir()
        if previous and previous.is_dir():
            package["archive_sdk"](previous, work / "previous.tar.gz")
            previous = work / "previous.tar.gz"
        cid = subprocess.check_output(["docker", "run", "--rm", "-d", "--pull=never",
                                       "--network=none", *mounts, args.builder_image, "sleep", "infinity"],
                                      text=True, timeout=60).strip()
        try:
            def execute(*command):
                subprocess.run(["docker", "exec", cid, *command], check=True)

            jobs = str(args.jobs)
            execute("cmake", "-S", "/src", "-B", "build", "-G", "Ninja",
                    "-DLLVM_DIR=/usr/lib/llvm-23/lib/cmake/llvm", "-DCMAKE_BUILD_TYPE=Release",
                    "-DCMAKE_CXX_COMPILER=/usr/bin/c++", "-DCMAKE_CXX_FLAGS_RELEASE=-O1 -DNDEBUG")
            execute("cmake", "--build", "build", "--parallel", jobs)
            execute("ctest", "--test-dir", "build", "--parallel", jobs, "--output-on-failure",
                    "--no-tests=error")
            execute("python3", "/src/compiler/package-sdk.py", "--build", "build", "sdk")
            subprocess.run(["docker", "cp", cid + ":/home/ubuntu/sdk", work / "sdk"], check=True)
        finally:
            subprocess.run(["docker", "stop", "-t", "1", cid], check=True, stdout=subprocess.DEVNULL, timeout=30)

        stage_release(work / "sdk", stage, package, args.developer_image, args.runtime_image, previous)
        if os.path.lexists(args.destination):
            raise FileExistsError(args.destination)
        stage.rename(args.destination)
        print(f"Verified Linux release in {args.destination}")


if __name__ == "__main__":
    main()
