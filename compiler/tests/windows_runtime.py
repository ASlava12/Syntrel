"""Run native Windows runtime checks with clang++ without building LLVM."""
from pathlib import Path
import subprocess
import tempfile


def main():
    compiler = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as work:
        def check(name, *units):
            binary = Path(work) / (name + ".exe")
            sources = [compiler / "runtime" / (part + ".cpp") for part in units]
            test = compiler / "tests" / (name + ".cpp")
            libraries = ["-lws2_32", "-ladvapi32", "-lbcrypt"] if "tcp" in units else []
            subprocess.run(["clang++", "-std=c++20", "-I", compiler / "include",
                            *sources, test, *libraries, "-o", binary], cwd=work, check=True)
            subprocess.run([binary], cwd=work, check=True, timeout=180)

        check("compiler_worker")
        for unit in ("console", "blob", "bigint"):
            check(unit + "_runtime_tests", unit)
        # Link all I/O objects directly so missing Win32 imports fail this test.
        check("list_runtime_tests", "tasks", "files", "file_tasks", "tcp",
              "child_process", "blob", "bigint", "list", "list_wire")


if __name__ == "__main__":
    main()
