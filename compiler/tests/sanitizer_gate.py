"""Exercise the sanitizer result gate with tiny real CTest projects."""
from pathlib import Path
from types import SimpleNamespace
import contextlib
import io
import platform
import json
import os
import runpy
import subprocess
from unittest.mock import Mock, patch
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
        assert row["blob_runtime"] == row["runtime"] == row["aot"] == "not_run"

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

    # The former O32 restriction must now fail the matrix if it returns.
    old_limit = "MIPS O32 packed functions support only the bigint, blob, list and float runtimes"
    rejection = subprocess.CompletedProcess([], 1, "", f"error[E_TARGET]: {old_limit}\n")
    with patch.object(subprocess, "run", return_value=rejection):
        for arch, cpu in (("mips", "mips"), ("mipsle", "mipsel")):
            result = api["probe"](gate, root / "trial.o", "linux-" + arch, cpu + "-unknown-linux-gnu")
            assert result["object"] == "failed", result

    # A linked object or a successful runtime test alone does not establish
    # that the compiled Syntrel program ran to completion.
    target = runpy.run_path(str(gate.with_name("check-task-target.py")))
    blob = b"blob_runtime passed\n"
    runtime = b"task_memory passed\n"
    both = runtime + b"task_borrow:trial passed\n"
    for status, output, text, memory, aot in [
        (0, b"", False, False, False),
        (0, blob, True, False, False),
        (0, blob + runtime, True, True, False),
        (1, blob + both, True, True, False),
        (0, both, False, True, True),
        (0, blob + both, True, True, True),
    ]:
        row = dict(blob_runtime="passed", runtime="passed", aot="passed")
        try:
            target["record"](row, subprocess.CompletedProcess([], status, output))
        except RuntimeError:
            assert not (text and memory and aot)
        else:
            assert text and memory and aot
        for key, passed in (("blob_runtime", text), ("runtime", memory), ("aot", aot)):
            assert row[key] == ("passed" if passed else "unconfirmed"), row

    # Cross tools must build the runtime for the very same target as trial.o.
    obj = root / "trial.o"
    obj.write_bytes(b"trial")
    with patch.object(subprocess, "run") as invoke:
        target["execute"](obj, "386", None)
        command = invoke.call_args.args[0]
        assert command[-1] == "qemu-i386"
        assert invoke.call_args.kwargs["env"]["CXX"] == "i686-linux-gnu-g++"
        target["execute"](obj, "loong64", "local-image")
        command = invoke.call_args.args[0]
        assert "CC=loongarch64-linux-gnu-gcc" in command
        assert "CXX=loongarch64-linux-gnu-g++" in command
        assert command[-1] == "qemu-loongarch64"
        assert "--network=none" in command and "--read-only" in command

    # Zig builds on the host. A GNU hard-float compiler in the image
    # would not match O32, nor would the big-endian GNU ELFv1 default.
    for arch, triple, emulator in [
        ("mips", "mips-linux-musleabi", "qemu-mips"),
        ("mipsle", "mipsel-linux-musleabi", "qemu-mipsel"),
        ("ppc64", "powerpc64-linux-musl", "qemu-ppc64"),
    ]:
        with patch.object(subprocess, "check_output", return_value=b"archive") as build, \
                patch.object(subprocess, "run") as invoke:
            target["execute"](obj, arch, "local-image")
            assert build.call_args.args[0][-3:] == ["--zig", triple, "--archive"]
            assert invoke.call_args.kwargs["input"] == b"archive"
            assert invoke.call_args.args[0][-2:] == ["--run-prebuilt", emulator]
        with patch.object(subprocess, "run") as invoke:
            target["execute"](obj, arch, None)
            assert invoke.call_args.args[0][-3:] == ["--zig", triple, emulator]

    # A container's host architecture must never receive the guest result.
    cli = root / "compiler/syntrel"
    cli.parent.mkdir()
    cli.write_bytes(b"cli")
    guest = dict(object="emitted", object_sha256=target["digest"](obj))
    untouched = dict(blob_runtime="not_run", runtime="not_run", aot="not_run")
    matrix.write_text(json.dumps(dict(cli_sha256=target["digest"](cli), revision=os.getenv("GITHUB_SHA"),
                                      targets={"linux-arm64": untouched, "linux-s390x": guest})))

    def cross(command, **kwargs):
        if command[0] == cli.resolve():
            assert command[5] == "linux-s390x"
            Path(command[4]).write_bytes(obj.read_bytes())
            return subprocess.CompletedProcess(command, 0)
        assert command[0] == "docker" and command[-1] == "qemu-s390x"
        return subprocess.CompletedProcess(command, 0, blob + both)

    argv = ["check-task-target.py", str(root), "--linux-arm64-image", "local-image", "--qemu", "s390x"]
    with patch.object(sys, "argv", argv), patch.object(subprocess, "run", cross):
        target["main"]()
    results = json.loads(matrix.read_text())["targets"]
    assert results["linux-arm64"] == untouched
    assert results["linux-s390x"]["runner"] == "container/qemu-s390x"
    assert all(results["linux-s390x"][key] == "passed" for key in untouched)

    # Validate COFF and the console PE before running any Windows probe.
    windows = runpy.run_path(str(gate.with_name("windows_memory.py")))
    check_machine = windows["check_machine"]
    pe = bytearray(256)
    pe[:2] = b"MZ"
    pe[60:64] = (64).to_bytes(4, "little")
    pe[64:70] = b"PE\0\0\x64\x86"
    pe[88:90] = b"\x0b\x02"
    pe[156:158] = b"\x03\0"
    exe = root / "probe.exe"
    exe.write_bytes(pe)
    check_machine(exe, "x64", executable=True)
    for contents, arch in [(pe, "arm64"), (pe[:90], "x64"), (pe[:156] + b"\x02\0", "x64"),
                           (pe[:88] + b"\x0b\x01" + pe[90:], "x64")]:
        exe.write_bytes(contents)
        try:
            check_machine(exe, arch, executable=True)
        except ValueError:
            pass
        else:
            raise AssertionError("invalid Windows binary accepted")

    # A GNU row must not satisfy a request for the MSVC ABI. Verify the
    # producer's revision and object digest before invoking the linker.
    trial = root / "trial.obj"
    trial.write_bytes(b"\x64\x86" + bytes(18))
    check_machine(trial, "x64")
    msvc = dict(guest, triple="x86_64-pc-windows-msvc", object_sha256=target["digest"](trial))
    revision = os.getenv("GITHUB_SHA")
    native = Mock(return_value=subprocess.CompletedProcess([], 0, blob + both))
    argv = ["check-task-target.py", str(root), "--windows-native"]
    with patch.object(sys, "argv", argv), patch.object(platform, "system", return_value="Windows"), \
            patch.object(platform, "machine", return_value="AMD64"), \
            patch.dict(sys.modules, windows_memory=SimpleNamespace(native=native)):
        for rev, row, reason in [
            ("different-revision", msvc, "revision changed"),
            (revision, dict(msvc, triple="x86_64-w64-windows-gnu"), "expected x86_64-pc-windows-msvc"),
            (revision, dict(msvc, object_sha256="changed"), "object changed"),
            (revision, msvc, None),
        ]:
            matrix.write_text(json.dumps(dict(revision=rev, targets={"windows-x64": row,
                                                                      "windows-x64-gnu": untouched})))
            errors = io.StringIO()
            try:
                with contextlib.redirect_stderr(errors):
                    target["main"]()
            except SystemExit as error:
                assert error.code == 2 and reason and reason in errors.getvalue(), errors.getvalue()
                native.assert_not_called()
            else:
                assert reason is None
                native.assert_called_once()
                results = json.loads(matrix.read_text())["targets"]
                assert results["windows-x64-gnu"] == untouched
                assert results["windows-x64"]["runner"] == "windows/msvc"
                assert all(results["windows-x64"][key] == "passed" for key in untouched)
