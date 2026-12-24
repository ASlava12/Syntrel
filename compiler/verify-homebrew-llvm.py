#!/usr/bin/env python3
"""Optional, isolated macOS AArch64 verification of the current LLVM bottle.

This is an explicit network test, not part of ordinary builds. It verifies
Homebrew metadata digests, relocates only temporary libraries, and removes
all downloaded packages and the build directory on exit. No brew install.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import urllib.request


def command(*args):
    subprocess.run([str(a) for a in args], check=True)


def read_json(url):
    with urllib.request.urlopen(url, timeout=30) as response:
        return json.load(response)


def verify(args, directory):
    root = Path(directory)
    print("Temporary directory:", root, flush=True)

    def retrieve(name):
        info = read_json(f"https://formulae.brew.sh/api/formula/{name}.json")
        version = info["versions"]["stable"]
        if name == "llvm" and version != args.version:
            raise RuntimeError(f"Requested LLVM {args.version}, current Homebrew formula is {version}")
        bottle = info["bottle"]["stable"]["files"][args.tag]
        digest = bottle["sha256"]
        url = f"https://ghcr.io/v2/homebrew/core/{name}/blobs/sha256:{digest}"
        if bottle["url"] != url:
            raise RuntimeError(f"Unexpected bottle URL for {name}")
        token = read_json(f"https://ghcr.io/token?service=ghcr.io&scope=repository:homebrew/core/{name}:pull")["token"]
        request = urllib.request.Request(url, headers={"Authorization": "Bearer " + token})
        archive = root / f"{name}.tar.gz"
        sha = hashlib.sha256()
        with urllib.request.urlopen(request, timeout=90) as response, archive.open("wb") as out:
            while chunk := response.read(4 * 1024 * 1024):
                sha.update(chunk)
                out.write(chunk)
        if sha.hexdigest() != digest:
            raise RuntimeError(f"SHA256 mismatch for {name}")
        print(f"{name} {version}: SHA256 {digest} verified", flush=True)
        command("tar", "-xf", archive, "-C", root)
        archive.unlink()
        entries = list((root / name).iterdir())
        if len(entries) != 1:
            raise RuntimeError(f"Unexpected package layout for {name}: {entries}")
        return name, entries[0]

    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as executor:
        packages = dict(executor.map(retrieve, ("llvm", "z3", "zstd")))

    def relocate(library):
        lib = library.resolve(strict=True)
        lines = subprocess.check_output(["otool", "-L", str(lib)], text=True).splitlines()[1:]
        changes = ["-id", str(lib)]
        placeholder = "@@HOMEBREW_PREFIX@@/opt/"
        for line in lines[1:]:
            link = line.strip().split(" (compatibility version", 1)[0]
            if link.startswith(placeholder):
                package, suffix = link.removeprefix(placeholder).split("/", 1)
                dest = packages.get(package, Path(args.brew_prefix) / "opt" / package) / suffix
                if not dest.is_file():
                    raise RuntimeError(f"Library dependency not available: {dest}")
                changes += ["-change", link, str(dest)]
        command("install_name_tool", *changes, lib)
        command("codesign", "--force", "--sign", "-", lib)
        command("otool", "-L", lib)

    # Derive dependency SONAMEs from LLVM itself, not a global installation.
    llvm_lib = packages["llvm"] / "lib" / f"libLLVM.{'.'.join(args.version.split('.')[:2])}.dylib"
    links = subprocess.check_output(["otool", "-L", str(llvm_lib)], text=True).splitlines()[2:]
    for line in links:
        link = line.strip().split(" (compatibility version", 1)[0]
        if link.startswith("@@HOMEBREW_PREFIX@@/opt/"):
            package, suffix = link.removeprefix("@@HOMEBREW_PREFIX@@/opt/").split("/", 1)
            if package in packages and package != "llvm":
                relocate(packages[package] / suffix)
    relocate(llvm_lib)
    build = root / "build"
    project = Path(__file__).resolve().parents[1]
    command("cmake", "-S", project, "-B", build,
            f"-DLLVM_DIR={packages['llvm'] / 'lib/cmake/llvm'}",
            f"-DLANG_REQUIRE_LLVM_VERSION={args.version}", "-DCMAKE_BUILD_TYPE=Release",
            f"-DCMAKE_CXX_COMPILER={args.cxx}")
    command("cmake", "--build", build, "--parallel", args.jobs)
    cli = build / "compiler/new-lang"
    links = subprocess.check_output(["otool", "-L", str(cli)], text=True)
    if str(llvm_lib.resolve()) not in links:
        raise RuntimeError("Built CLI did not link the isolated LLVM library")
    print(links, flush=True)
    version = subprocess.check_output([str(cli), "--version"], text=True).strip()
    print(version, flush=True)
    if version != f"LLVM headers: {args.version}; LLVM runtime: {args.version}":
        raise RuntimeError("LLVM headers/runtime release mismatch")
    if args.reference_cli:
        # Exercise both session compilers. Each checkpoint is also built
        # from scratch by both releases and checked against the same oracle.
        for session, reference in ((cli, args.reference_cli), (args.reference_cli, cli)):
            command(sys.executable, project / "compiler/benchmark-session.py",
                    "--cli", session, "--reference-cli", reference, "--mixed", "--resources",
                    "--edits", 10, "--compare-every", 1, "--cache-bytes", 131072, "--require-skip")
    command("ctest", "--test-dir", build, "--parallel", args.jobs, "--output-on-failure")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True)
    parser.add_argument("--tag", required=True, help="Current macOS AArch64 Homebrew bottle tag")
    parser.add_argument("--temp-root", default="/private/tmp")
    parser.add_argument("--brew-prefix", default="/opt/homebrew")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "/opt/homebrew/opt/llvm/bin/clang++"))
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--reference-cli", type=Path, help="compare both session directions with another LLVM release")
    args = parser.parse_args()
    if args.reference_cli:
        args.reference_cli = args.reference_cli.resolve(strict=True)
        version = subprocess.check_output([args.reference_cli, "--version"], text=True, timeout=15).strip()
        headers, separator, runtime = version.partition("; LLVM runtime: ")
        if not separator or not runtime or headers != "LLVM headers: " + runtime:
            parser.error("reference compiler must report matching LLVM headers and runtime")
        if runtime == args.version:
            parser.error("reference compiler must use a different LLVM release")
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        parser.error("This verifier is for macOS AArch64 only")
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if shutil.disk_usage(args.temp_root).free < 5 * 1024**3:
        parser.error("At least 5 GiB of temporary free space is required")
    with tempfile.TemporaryDirectory(prefix="lang-llvm-", dir=args.temp_root) as directory:
        verify(args, directory)
    print("Exact release verified; temporary packages and build removed.", flush=True)


if __name__ == "__main__":
    main()
