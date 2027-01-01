"""Exercise the sanitizer result gate with tiny real CTest projects."""
from pathlib import Path
import subprocess
import sys
import tempfile

gate = Path(__file__).resolve().parents[1] / "check-sanitizers.py"
names = ("runtime_asan_ubsan", "runtime_tsan", "aot_asan", "native_result_asan", "aot_tsan")


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    report = root / "sanitizers.xml"

    def run(entries, passes=False, extra=""):
        tests = [f'add_test({name} "{Path(sys.executable).as_posix()}" "-c" "raise SystemExit({code})")'
                 for name, code in entries]
        (root / "CTestTestfile.cmake").write_text("\n".join(tests) + "\n" + extra)
        result = subprocess.run([sys.executable, gate, root], capture_output=True, text=True, timeout=30)
        if (result.returncode == 0) != passes:
            raise AssertionError((entries, extra, result))

    good = [(name, 0) for name in names]
    run(good, passes=True)
    # A previous green report must never satisfy an incomplete run.
    saved = report.read_bytes()
    for missing in names:
        report.write_bytes(saved)
        run([entry for entry in good if entry[0] != missing])
    run(good, extra="set_tests_properties(aot_tsan PROPERTIES DISABLED TRUE)")
    run(good[:-1] + [("aot_tsan", 77)], extra="set_tests_properties(aot_tsan PROPERTIES SKIP_RETURN_CODE 77)")
    run(good[:-1] + [("aot_tsan", 1)])
    report.write_bytes(saved)
    run([])
