"""Cross-check packed BSD objects against Clang, optionally run with Linux startup."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile


def header(path):
    data = path.read_bytes()
    assert data[:4] == b"\x7fELF", path
    order = "<" if data[5] == 1 else ">"
    flags = struct.unpack_from(order + "I", data, 48 if data[4] == 2 else 36)[0]
    return data[4:9], data[16:20], flags


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("syntrel")
    parser.add_argument("--clang", default="clang")
    parser.add_argument("--lld", default="ld.lld")
    parser.add_argument("--linux-probes", type=Path, help="link Linux startup with Zig for QEMU")
    args = parser.parse_args()
    base = Path(__file__).resolve().parents[2]
    targets = subprocess.check_output([args.syntrel, "targets"], text=True).splitlines()
    with tempfile.TemporaryDirectory() as tmp:
        obj, driver, combined = (Path(tmp) / s for s in ("add.o", "driver.o", "combined.o"))
        checked = 0
        for line in targets:
            name, triple = line.split()
            system, arch = name.split("-", 1)
            if system not in ("freebsd", "netbsd", "openbsd", "dragonfly"):
                continue
            subprocess.run([args.syntrel, "emit-object", base / "examples/working/fixed_add.lsyn",
                            "add", obj, name], check=True)
            subprocess.run([args.clang, "-target", triple, "-ffreestanding", "-fno-stack-protector",
                            "-fPIC", "-O2", "-I", base / "compiler/include", "-c",
                            base / "examples/portable/driver.c", "-o", driver], check=True)
            assert header(driver) == header(obj), (name, header(driver), header(obj))
            subprocess.run([args.lld, "-r", driver, obj, "-o", combined], check=True)
            if args.linux_probes:
                args.linux_probes.mkdir(parents=True, exist_ok=True)
                cpu = {"386": "x86", "x64": "x86_64", "arm64": "aarch64",
                       "ppc64": "powerpc64"}.get(arch, arch)
                abi = "musleabihf" if arch == "arm" and system != "openbsd" else "musl"
                if arch == "arm" and system == "openbsd":
                    abi = "musleabi"
                subprocess.run(["zig", "cc", "-target", f"{cpu}-linux-{abi}", "-static",
                                combined, "-o", args.linux_probes / name], check=True)
            print(name, "OK", flush=True)
            checked += 1
        assert checked


if __name__ == "__main__":
    main()
