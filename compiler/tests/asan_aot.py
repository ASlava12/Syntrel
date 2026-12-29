"""Verify instrumentation before linking, then run each sanitized host process."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

emit, cxx, nm, runtime = sys.argv[1:]
fixtures = Path(__file__).parent / "fixtures"
env = os.environ.copy()
for key, flags in (("ASAN_OPTIONS", "halt_on_error=1:detect_stack_use_after_return=1"),
                   ("UBSAN_OPTIONS", "halt_on_error=1")):
    env[key] = ":".join(filter(None, (env.get(key), flags)))


def check_imports(name, symbols, *, loads=True, ubsan=False):
    # ASan init alone also appears in files with no checked memory accesses.
    required = ["__asan_report_store"]
    if loads:
        required.append("__asan_report_load")
    if ubsan:
        required.append("__ubsan_handle_")
    for marker in required:
        if marker not in symbols:
            raise RuntimeError(f"{name}: missing {marker}")


archive = subprocess.check_output([nm, "-A", "-u", runtime], text=True, timeout=15)
for unit in ("process_runner", "bigint", "blob", "list", "tasks", "console"):
    member = f"{unit}.cpp.o"
    check_imports(member, "\n".join(line for line in archive.splitlines() if member in line), ubsan=True)

with tempfile.TemporaryDirectory() as work:
    for name, output in (("closure_ownership", b""), ("ownership_conditions", b""),
                         ("task_take", b""), ("task_resource_cleanup", b"failed\nsuccess\n")):
        for level in ("O0", "O2"):
            app = Path(work) / f"{name}-{level}"
            obj = app.with_suffix(".o")
            subprocess.run([emit, fixtures / f"{name}.lsyn", level, obj], timeout=30, check=True)
            # Scalar condition tests can keep all reads in registers.
            imports = subprocess.check_output([nm, "-u", obj], text=True, timeout=15)
            check_imports(obj, imports, loads=name != "ownership_conditions")
            subprocess.run([cxx, "-pthread", "-fsanitize=address,undefined", obj, runtime,
                            "-o", app], timeout=30, check=True)
            result = subprocess.run([app], env=env, capture_output=True, timeout=30)
            if (result.returncode, result.stdout, result.stderr) != (0, output, b""):
                raise RuntimeError(f"{name} {level}: {result}")
            print(name, level, "passed")
