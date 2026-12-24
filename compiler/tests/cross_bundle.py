"""Link and run a timed ELF bundle with the cross toolchain's own musl loader."""
import os
from pathlib import Path
import shutil
import subprocess
import sys

arch, cxx, directory, image = sys.argv[1:]
work = Path(directory)
compiler = Path(__file__).resolve().parents[1]
runtime = compiler / "runtime"
bundle = work / f"{arch}-bundle"
components = bundle / "components"
components.mkdir(parents=True)
loader = subprocess.check_output([cxx, "-print-file-name=libc.so"], text=True).strip()
shutil.copyfile(loader, bundle / "libc.so")
(bundle / "libc.so").chmod(0o755)
base = [cxx, "-std=c++20", "-O2", "-I", compiler / "include", "-pthread"]
link = ["-static-libstdc++", "-static-libgcc"]
subprocess.run([*base, *link, runtime / "bundle_main.cpp", work / f"{arch}-process-runner.o",
                work / f"{arch}-index.o", f"-Wl,--dynamic-linker,/artifacts/{bundle.name}/libc.so",
                "-o", bundle / "run"], check=True)
runner = bundle / "timed.o"
subprocess.run([*base, "-fPIC", "-DLANG_TIMED_LAUNCHER", "-c", runtime / "process_runner.cpp",
                "-o", runner], check=True)
exports = bundle / "exports.map"
exports.write_text("{ global: new_lang_bundle_entry_v1; new_lang_bundle_info_v2; "
                   "new_lang_bundle_run_timed_v1; local: *; };\n")
for slot, profile in enumerate(("quick", "spin")):
    subprocess.run([*base, *link, "-shared", "-Wl,-z,defs", f"-Wl,--version-script={exports}",
                    work / f"{arch}-{profile}.o", runner, "-o", components / f"{slot}.so"], check=True)

env = []
reserve = os.environ.get("LANG_CROSS_QEMU_RESERVED_VA")
if reserve and arch == "x86_64":
    env = ["-e", f"QEMU_RESERVED_VA={reserve}", "--tmpfs", "/tmp:size=4m"]
subprocess.run(["docker", "run", *env, "--pull", "never", "--rm", "--network", "none", "--read-only",
                "--cap-drop", "ALL", "--security-opt", "no-new-privileges",
                "--mount", f"type=bind,source={work},target=/artifacts,readonly",
                "--entrypoint", "/bin/sh", image, "-ec", """
    timeout -s KILL 6 "$1" quick
    status=0
    timeout -s KILL 6 "$1" --portable spin || status=$?
    test "$status" = 124
""", "bundle", f"/artifacts/{bundle.name}/run"], check=True, timeout=20)
print(f"Linux {arch} dynamic bundle: normal exit and deadline passed")
