"""Verify instrumentation before linking, then run each sanitized host process."""
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile

mode, emit, cxx, nm, runtime = sys.argv[1:]
fixtures = Path(__file__).parent / "fixtures"
env = os.environ.copy()
cases = {"task_boundary": b"", "task_borrow": b"", "task_take": b"",
         "task_resource_cleanup": b"failed\nsuccess\n"}
if mode == "asan":
    from resource_exit_cases import resource_cases

    flags = "address,undefined"
    program, events = resource_cases()
    cases["resource_exits"] = "".join(line + "\n" for line, _ in events).encode()
    cases["interface_ownership"] = b""
    cases["ownership_transfer"] = b""
    cases["callback_ownership"] = b""
    cases.update(grouped_writeback=b"", joint_writeback=b"", nested_access=b"",
                 closure_ownership=b"", ownership_conditions=b"", result_reachability=b"")
    cases["resource_arguments"] = (b"attempt\nouter\nattempt\nacquire\ninner\nouter\n"
                                   + b"acquire\ninner\nattempt\nouter\n" * 2)
    options = {"ASAN_OPTIONS": "halt_on_error=1:detect_stack_use_after_return=1",
               "UBSAN_OPTIONS": "halt_on_error=1"}
elif mode == "tsan":
    flags = "thread"
    cases["task_scalar_join"] = b""
    options = {"TSAN_OPTIONS": "halt_on_error=1:abort_on_error=0:exitcode=66"}
else:
    raise ValueError(mode)
for key, value in options.items():
    env[key] = ":".join(filter(None, (env.get(key), value)))


def check_imports(name, symbols, *, unit=None, probe=False):
    # Sanitizer init alone also appears in files with no checked accesses.
    if mode == "asan":
        required = ["__asan_report_store"]
        if name != "ownership_conditions":
            required.append("__asan_report_load")
        if unit:
            required.append("__ubsan_handle_")
        if unit == "cancel_probe":
            required.append("__asan_address_is_poisoned")
    else:
        required = ["__tsan_write", "__tsan_read"]
        if unit == "tasks":
            required.append("__tsan_atomic32_store")
        if not unit:
            required.extend(["__tsan_atomic32_load", "syntrel_task_cancel_flag"])
            if not probe:
                required.append("syntrel_tasks_run" if name == "task_scalar_join" else "syntrel_tasks_managed")
    if probe:
        required.extend(["syntrel_probe_managed", "syntrel_probe_poll"])
    for marker in required:
        if marker not in symbols:
            raise RuntimeError(f"{name}: missing {marker}")


def run_case(root, name, level, *, control=False, probe=False):
    variant = "tsan-control" if control else mode
    suffix = "-cancel" if probe else ""
    app = root / f"{name}-{level}-{variant}{suffix}"
    obj = app.with_suffix(".o")
    source = fixtures / f"{name}.lsyn"
    if name == "resource_exits":
        source = root / source.name
        source.write_text(program)
    command = [emit, source, level, obj, variant]
    if probe:
        command.append("cancel")
    subprocess.run(command, timeout=30, check=True)
    imports = subprocess.check_output([nm, "-u", obj], text=True, timeout=15)
    check_imports(name, imports, probe=probe)
    if not probe and "syntrel_probe_" in imports:
        raise RuntimeError(f"{name}: unexpected cancellation probe")
    if ("syntrel_tsan_control" in imports) != control:
        raise RuntimeError(f"{name}: unexpected control instrumentation")
    subprocess.run([cxx, "-pthread", f"-fsanitize={flags}", obj, runtime,
                    "-o", app], timeout=30, check=True)
    if probe:
        for threshold in (1, 32, 1024):
            settings = dict(env, SYNTREL_PROBE_POLLS=str(threshold))
            result = subprocess.run([app], env=settings, capture_output=True, timeout=30)
            message = f"poll threshold {threshold} reached, cancelled and released\n".encode()
            if (result.returncode, result.stdout, result.stderr) != (0, cases[name], message):
                raise RuntimeError(f"{name} {level} threshold {threshold}: {result}")
            print(name, level, variant, message.decode().strip())
        return
    result = subprocess.run([app], env=env, capture_output=True, timeout=30)
    if control:
        if (result.returncode != 66 or b"ThreadSanitizer: data race" not in result.stderr
                or not re.search(rb"syntrel_tsan_control\b", result.stderr)
                or b"read of size 4" not in result.stderr.lower()
                or b"write of size 4" not in result.stderr.lower()):
            raise RuntimeError(f"expected a race on the control word: {result}")
    elif (result.returncode, result.stdout, result.stderr) != (0, cases[name], b""):
        raise RuntimeError(f"{name} {level}: {result}")
    print(name, level, variant, "passed")


# Each source below also runs as a valid instrumented program at O0 and O2.
# The two vertical bars mark the exact diagnostic span in the edited source.
rejections = [
    ("callback_ownership", "(Int, take Key)", "(Int, borrow Key)", "E_COPY", "[] = |Parcel|"),
    ("callback_ownership", "second, label", "second, read", "E_TYPE", "second, |read|)"),
    ("callback_ownership", "[] = read", "[] = label", "E_TYPE", "[] = |label|"),
    ("callback_ownership", "borrow parcel.item", "take parcel.item", "E_ACCESS", "|take| parcel.item"),
    ("callback_ownership", "f(id, take item)", "f(id, item)", "E_ACCESS", "f(id, |item|)"),
    ("callback_ownership", "take second", "take first", "E_MOVE", "apply(7, take |first|, label)"),
    ("ownership_transfer", "val Envelope(payload) = take box\n    return Some(consume(take payload??))",
     "return Some(consume(take box.wrapped??))", "E_MOVE", "consume(take box.|wrapped|??)"),
    ("ownership_transfer", "return Ok(consume(take outcome??))",
     "ignore consume(take outcome??)\n    return Ok(consume(take outcome??))",
     "E_MOVE", "return Ok(consume(take |outcome|??))"),
    *[("ownership_transfer", f"take {name}:", f"{mode} {name}:", "E_MOVE",
       f"consume(take |{name}|{suffix})")
      for mode in ("borrow", "inout")
      for name, suffix in (("token", ""), ("pending", "??"), ("outcome", "??"))],
    ("task_borrow", 'read(borrow parcel) + "!"', "consume(take parcel)",
     "E_ACCESS", "second = group.spawn(() => consume(take |parcel|))"),
    ("task_borrow", 'read(borrow parcel) + "!"', 'consume(take parcel) + "!"',
     "E_ACCESS", '=> consume(take |parcel|) + "!"'),
    ("task_borrow", "read(borrow parcel))", "consume(take parcel))",
     "E_MOVE", '=> read(borrow |parcel|) + "!"'),
    ("task_borrow", "read(borrow input)", "consume(take input)",
     "E_MOVE", "=> consume(take |input|)"),
    ("task_borrow", "return Ok(a + b)", "return Ok(a + consume(take input))",
     "E_MOVE", "return Ok(a + consume(take |input|))"),
    ("task_boundary", "first = group.spawn(() => local(n))", "first = group.spawn(() => apply(f, n))",
     "E_TASK", "=> apply(|f|, n)"),
    ("task_boundary", "first = group.spawn(() => local(n))", "first = group.spawn(() => f(n) + 1)",
     "E_TASK", "=> |f(n)| + 1"),
    ("task_boundary", "first = group.spawn(() => local(n))", "first = group.spawn(() => identity.get())",
     "E_TASK", "=> |identity.get()|"),
    ("task_boundary", "first = group.spawn(() => local(n))", "first = group.spawn(() => (Shared(n), n))",
     "E_TASK", "=> |(Shared(n), n)|"),
    ("task_boundary", "first = group.spawn(() => local(n))", "first = group.spawn(() => (inc, n))",
     "E_TASK", "=> |(inc, n)|"),
    ("interface_ownership", "increase(inout a, b)", "increase(inout a, a)",
     "E_ACCESS", "increase(inout a, |a|)"),
    ("interface_ownership", "return T.finish(take value)", "ignore T.finish(take value)\n    return T.finish(take value)",
     "E_MOVE", "return T.finish(take |value|)"),
    ("grouped_writeback", "inout rows[k].c", "inout rows[k].a",
     "E_ACCESS", "inout rows[k].|a|"),
    ("joint_writeback", "inout rows[j].high", "inout rows[j].low",
     "E_ACCESS", "inout rows[j].|low|"),
    ("nested_access", "copy(inout xs[i].pair.a, xs[j].pair.b)", "copy(inout xs[i].pair.a, xs[j].pair.a)",
     "E_ACCESS", "copy(inout xs[i].pair.a, xs[j].pair.|a|)"),
    ("nested_access", "fill(xs[j].pair.a, inout xs[i].pair.b)", "fill(xs[j].pair.b, inout xs[i].pair.b)",
     "E_ACCESS", "fill(xs[j].pair.b, inout xs[i].pair.|b|)"),
    ("ownership_conditions", "flag and false and gate(take a)", "flag and true and gate(take a)",
     "E_MOVE", "assert a.|value| == 1"),
    ("ownership_conditions", "update(inout key, inspect(borrow key) == 7)", "update(inout key, gate(take key))",
     "E_ACCESS", "update(inout key, gate(take |key|))"),
    ("closure_ownership", "() => () => snapshot", "() => () => key.value",
     "E_COPY", "() => () => |key|.value"),
    ("resource_arguments", "fail and false and attempt(fail)?", "fail and true and attempt(fail)?",
     "E_RESOURCE", "fail and true and attempt(fail)|?|"),
    ("task_take", "group.spawn(() => finish(take right))", "group.spawn(() => finish(take left))",
     "E_MOVE", "val second = group.spawn(() => finish(take |left|))"),
    ("task_resource_cleanup", "    defer:\n        Handle.close(take h)\n", "",
     "E_RESOURCE", "(group.join(first)|?|, group.join(second))"),
    ("task_resource_cleanup", "Handle.close(take h)", "Handle.close(take h)\n        Handle.close(take h)",
     "E_MOVE", "Handle.close(take h)\n        Handle.close(take |h|)"),
]


def check_rejections(root):
    for name, old, new, code, location in rejections:
        if name not in cases:
            if mode == "asan":
                raise RuntimeError(f"{name}: missing positive control")
            continue
        original = (fixtures / f"{name}.lsyn").read_text()
        if original.count(old) != 1:
            raise RuntimeError(f"{name}: ambiguous edit {old!r}")
        source = original.replace(old, new).encode()
        before, token, after = location.encode().split(b"|")
        anchor = before + token + after
        if source.count(anchor) != 1:
            raise RuntimeError(f"{name}: ambiguous diagnostic location {location!r}")
        begin = source.index(anchor) + len(before)
        expected = f"{code} {begin} {begin + len(token)}\n".encode()
        path = root / f"{name}-invalid.lsyn"
        path.write_bytes(source)
        result = subprocess.run([emit, path, "--check"], capture_output=True, timeout=30)
        if (result.returncode, result.stdout, result.stderr) != (3, b"", expected):
            raise RuntimeError(f"{name}: expected {expected!r} at {location!r}, got {result}")
        print(name, code, location, "rejected as expected")


archive = subprocess.check_output([nm, "-A", "-u", runtime], text=True, timeout=15)
for unit in ("process_runner", "bigint", "blob", "list", "tasks", "console", "cancel_probe"):
    member = f"{unit}.cpp.o"
    check_imports(member, "\n".join(line for line in archive.splitlines() if member in line), unit=unit)

with tempfile.TemporaryDirectory() as work:
    check_rejections(Path(work))
    for level in ("O0", "O2"):
        for name in cases:
            run_case(Path(work), name, level)
        run_case(Path(work), "task_resource_cleanup", level, probe=True)
        if mode == "tsan":
            for name in ("task_scalar_join", "task_resource_cleanup"):
                run_case(Path(work), name, level, control=True)
