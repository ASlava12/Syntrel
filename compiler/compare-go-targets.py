"""Compare the local Go port list to actual Syntrel object emission, not OS support."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def platform(name):
    system, arch = name.split("-", 1)
    system = {"macos": "darwin"}.get(system, system)
    arch = arch.removeprefix("simulator-").removesuffix("-gnu")
    return system + "/" + {"x64": "amd64"}.get(arch, arch)


def output(*args):
    return subprocess.check_output(args, text=True, timeout=60).splitlines()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("syntrel")
    parser.add_argument("--go", default="go")
    args = parser.parse_args()
    ports = set(output(args.go, "tool", "dist", "list"))
    src = Path(__file__).resolve().parents[1] / "examples/working/fixed_add.lsyn"
    objects = {}
    with tempfile.TemporaryDirectory() as tmp:
        for line in output(args.syntrel, "targets"):
            name, _ = line.split("\t")
            obj = Path(tmp) / "probe.o"
            result = output(args.syntrel, "emit-object", src, "add", obj, name, "--report")
            if "entry\tsyntrel_entry" not in result or not obj.stat().st_size:
                raise RuntimeError(name)
            obj.unlink()
            objects.setdefault(platform(name), []).append(name)
    print(output(args.go, "version")[0])
    for port in sorted(ports):
        print(port, ",".join(objects.get(port, [])) or "-", sep="\t")
    for system in ("Linux", "Windows", "Android", "FreeBSD", "NetBSD", "OpenBSD", "DragonFly"):
        subset = {port for port in ports if port.startswith(system.lower() + "/")}
        print(f"{system} fixed_add object only: {len(subset.intersection(objects))}/{len(subset)}")
    if any(port.startswith("plan9/") for port in objects):
        print("Plan 9 objects are intermediate ELF inputs to syntrel build, not Plan 9 linker objects.")
    print(f"fixed_add object only: {len(ports.intersection(objects))}/{len(ports)}")


if __name__ == "__main__":
    main()
