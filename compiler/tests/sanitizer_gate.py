"""Exercise the sanitizer result gate with tiny real CTest projects."""
from pathlib import Path
import json
import runpy
import subprocess
from unittest.mock import patch
import sys
import tempfile

gate = Path(__file__).resolve().parents[1] / "check-sanitizers.py"
names = ("runtime_asan_ubsan", "runtime_tsan", "aot_asan", "native_result_asan", "aot_tsan")


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    report = root / "sanitizers.xml"

    def run(entries, passes=False, extra="", omit=None):
        tests = []
        for name, code in entries:
            # Put markers past the default CTest truncation point.
            program = "print('x'*2048)"
            if name.startswith("aot_"):
                for level in ("O0", "O2"):
                    if (name, level) != omit:
                        program += f";print('task_borrow {level} {name[4:]} passed')"
            program += f";raise SystemExit({code})"
            tests.append(f'add_test({name} "{Path(sys.executable).as_posix()}" "-c" "{program}")')
        (root / "CTestTestfile.cmake").write_text("\n".join(tests) + "\n" + extra)
        result = subprocess.run([sys.executable, gate, root], capture_output=True, text=True, timeout=30)
        if (result.returncode == 0) != passes:
            raise AssertionError((entries, extra, result))

    good = [(name, 0) for name in names]
    run(good, passes=True)
    # A previous green report must never satisfy an incomplete run.
    saved = report.read_bytes()
    for name in ("aot_asan", "aot_tsan"):
        for level in ("O0", "O2"):
            run(good, omit=(name, level))
    for missing in names:
        report.write_bytes(saved)
        run([entry for entry in good if entry[0] != missing])
    run(good, extra="set_tests_properties(aot_tsan PROPERTIES DISABLED TRUE)")
    run(good[:-1] + [("aot_tsan", 77)], extra="set_tests_properties(aot_tsan PROPERTIES SKIP_RETURN_CODE 77)")
    run(good[:-1] + [("aot_tsan", 1)])
    report.write_bytes(saved)
    matrix = root / "safety-matrix.json"
    matrix.write_text("stale")
    run([])
    assert not matrix.exists()

    # Feed the matrix only a known-good host result. It cannot confer
    # execution status on any of the independently emitted objects.
    api = runpy.run_path(str(gate))
    report.write_bytes(saved)
    host = api["host_results"](report)
    assert host == dict.fromkeys(names, "passed")
    rows = "android-arm64\taarch64-linux-android24\nriscv64-none\triscv64-unknown-none-elf\n"

    def emit(command, **kwargs):
        obj = Path(command[4])
        assert not obj.exists(), "stale object"
        if command[5] == "riscv64-none":
            return subprocess.CompletedProcess(command, 1, "",
                "error[E_TARGET]: riscv64-unknown-none-elf cannot use runtime blob via trial\n")
        obj.write_bytes(b"test")
        return subprocess.CompletedProcess(command, 0,
            "target\taarch64-unknown-linux-android24\nentry\tsyntrel_entry_values\nobject_bytes\t4\n"
            "runtime\tblob\nruntime\ttasks\nundefined\tsyntrel_tasks_managed\n", "")

    with patch.object(subprocess, "check_output", return_value=rows), patch.object(subprocess, "run", emit):
        api["write_matrix"](gate, matrix, host, 0)
    data = json.loads(matrix.read_text())
    assert data["host"]["tests"] == host
    assert data["targets"]["android-arm64"]["object"] == "emitted"
    assert data["targets"]["riscv64-none"]["object"] == "unsupported"
    for row in data["targets"].values():
        assert row["runtime"] == row["aot"] == "not_run"

    for bad in (subprocess.CompletedProcess([], 0, "", ""),
                subprocess.CompletedProcess([], 1, "", "error[E_TARGET]: unexpected rejection"),
                subprocess.CompletedProcess([], -6, "", "")):
        with patch.object(subprocess, "check_output", return_value=rows), patch.object(subprocess, "run", return_value=bad):
            try:
                api["write_matrix"](gate, matrix, host, 0)
            except ValueError:
                assert all(row["object"] == "failed" for row in json.loads(matrix.read_text())["targets"].values())
            else:
                raise AssertionError(bad)

    # A linked object or a successful runtime test alone does not establish
    # that the compiled Syntrel program ran to completion.
    target = runpy.run_path(str(gate.with_name("check-task-target.py")))
    runtime = b"task_memory passed\n"
    both = runtime + b"task_borrow:trial passed\n"
    for status, output, memory, aot in [
        (0, b"", "unconfirmed", "unconfirmed"),
        (0, runtime, "passed", "unconfirmed"),
        (1, both, "passed", "unconfirmed"),
        (0, both, "passed", "passed"),
    ]:
        row = dict(runtime="passed", aot="passed")
        try:
            target["record"](row, subprocess.CompletedProcess([], status, output))
        except RuntimeError:
            assert aot != "passed"
        else:
            assert aot == "passed"
        assert row == dict(runtime=memory, aot=aot)
