"""Install, relocate and exercise the SDK outside the source and build trees."""
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile

PACKAGER = Path(__file__).resolve().parents[1] / "package-sdk.py"


def check_tutorial_links(tutorial):
    # Check the relocated files, without consulting the repository. Ignore
    # fenced and inline code, including Syntrel calls like decode::[Int](raw).
    linked = set()
    for page in [*tutorial.glob("*.md"), tutorial.parent / "examples/kv/README.md",
                 *tutorial.parent.glob("examples/protocol/**/README.md"),
                 tutorial.parent / "examples/edge/http/contract/README.md"]:
        text = page.read_text(encoding="utf-8")
        text = re.sub(r"^`{3}[^\n]*\n.*?^`{3}[ \t]*$", "", text, flags=re.M | re.S)
        text = re.sub(r"`[^`\n]*`", "code", text)
        for link in re.findall(r"\[[^\]\n]+\]\(([^\s)]+)\)", text):
            if link.startswith(("https://", "http://")):
                continue
            path, _, anchor = link.partition("#")
            assert not Path(path).is_absolute(), (page, link)
            target = (page.parent / path if path else page).resolve()
            assert tutorial.parent in target.parents and target.exists(), (page, link)
            linked.add(target)
            if anchor:
                headings = re.findall(r"^#+ (.+)$", target.read_text(encoding="utf-8"), re.M)
                assert anchor in {re.sub(r"[^\w -]", "", h.lower()).replace(" ", "-")
                                  for h in headings}, (page, link)
    for name in ("tutorial/implementation.md", "examples/row_totals.lsyn",
                 "examples/edge/src/worker.lsyn", "examples/kv/src/service.lsyn"):
        assert tutorial.parent / name in linked, name


def smoke(root, work):
    sample = root / "share/syntrel/examples/log_summary.lsyn"
    metadata = json.loads((root / "share/syntrel/sdk.json").read_text())
    # Packaging adds host details to sdk.json. Verify them as part of the
    # inventory, then compare the compiler with the complete release record.
    release = metadata
    if (root / "manifest.json").exists():
        _, manifest = runpy.run_path(str(PACKAGER))["verify"](root, with_manifest=True)
        release = json.loads(manifest)["release"]
    notes = (root / "share/syntrel/CHANGELOG.md").read_text(encoding="utf-8")
    heading = next(line for line in notes.splitlines() if line.startswith("## "))
    assert heading.split()[1] == metadata["version"], heading
    archives = root / metadata["runtime"]
    assert (root / metadata["stdlib"] / "std/json.lsyn").is_file()
    assert (root / metadata["stdlib"] / "std/reader.lsyn").is_file()
    assert (root / metadata["stdlib"] / "std/writer.lsyn").is_file()
    for module in ("fields", "fieldgen", "digest", "http", "riscv_virt", "atomic", "ring", "scheduler", "frames", "sv39", "elf64", "ui", "ui_local", "child", "storage", "testing", "verify"):
        assert (root / metadata["stdlib"] / f"std/{module}.lsyn").is_file()
        assert f"share/syntrel/stdlib/std/{module}.lsyn" in metadata["interface_sha256"]
    assert (root / metadata["stdlib"] / "std/uri.lsyn").is_file()
    assert "share/syntrel/stdlib/std/uri.lsyn" in metadata["interface_sha256"]
    assert (root / metadata["stdlib"] / "std/ip.lsyn").is_file()
    assert "share/syntrel/stdlib/std/ip.lsyn" in metadata["interface_sha256"]
    assert (root / metadata["stdlib"] / "std/bytes.lsyn").is_file()
    assert "share/syntrel/stdlib/std/bytes.lsyn" in metadata["interface_sha256"]
    assert (root / "include/lang/process_abi.h").is_file()
    cli = work / "driver"
    cli.symlink_to(root / "bin/syntrel")
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DYLD_", "LD_"))}
    env["PATH"] = "/usr/bin:/bin"
    if sys.platform == "darwin":
        env.pop("SDKROOT", None)
    data = b'{"level":"INFO","message":"example"}\n'
    expected = b'{"debug":0,"info":1,"warn":0,"error":0}\n'

    def run(*cmd, stdin=b"", status=0, cwd=work):
        p = subprocess.run(cmd, input=stdin, env=env, cwd=cwd, capture_output=True, timeout=60)
        if p.returncode != status:
            raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))
        return p

    assert ("LLVM runtime: " + metadata["llvm"]) in run(cli, "--version").stdout.decode()
    report = json.loads(run(cli, "--version", "--json").stdout)
    expected_report = {"release": release, "llvm_runtime": metadata["llvm"]}
    assert json.dumps(report, sort_keys=True) == json.dumps(expected_report, sort_keys=True), report
    assert b"E_ARGUMENT" in run(cli, "--version", "--bogus", status=1).stderr
    assert metadata["abi_versions"] == dict(native=1, process=1, component=1, bundle_entry=1,
                                            bundle_info=2, bundle_timed=1)
    assert metadata["formats"] == dict(module="lang-source-utf8-1", package_lock=1, registry=1)
    for name, digest in metadata["interface_sha256"].items():
        assert hashlib.sha256((root / name).read_bytes()).hexdigest() == digest, name
    packet_checks = root / "share/syntrel/examples/protocol/packet_checks.lsyn"
    assert b"removed left shift" in run(cli, "prove", "--checks", packet_checks, "field").stdout
    assert b"kept array index" in run(cli, "prove", "--checks", packet_checks, "byte_at").stdout
    guarded = run(cli, "prove", "--checks", packet_checks, "read_field").stdout
    assert b"branch at" in guarded and guarded.count(b"removed array index") == 2, guarded
    assert b"left >= right" in run(cli, "prove", "--checks", packet_checks, "remaining").stdout
    delta = run(cli, "prove", "--checks", packet_checks, "delta").stdout
    assert b"result [-32767, 32767]" in delta and delta.count(b"requires at") == 4, delta
    lease = root / "share/syntrel/examples/edge/models/lease.lsyn"
    assert b"proved in model" in run(cli, "prove", "--model", lease, "lease").stdout
    assert b"counterexample" in run(cli, "prove", "--model", lease, "partition", status=1).stdout
    ui = root / "share/syntrel/examples/ui"
    run(cli, "check", ui / "dialog.lsyn")
    worker = run(cli, "test", "--both", ui / "tests/worker_test.lsyn")
    assert b"silent_worker" in worker.stdout and b"5 passed" in worker.stdout, worker
    page = run(cli, "start", ui / "transcript.lsyn", stdin=(ui / "messages.jsonl").read_bytes()).stdout
    assert page.count(b"<article>") == 4 and b"&lt;button&gt;" in page
    portable = root / "share/syntrel/examples/portable"
    for example in ("driver.c", "samples.lsyn", "file_copy.lsyn", "tcp_echo.lsyn", "join_args.lsyn", "portable_tasks.lsyn", "stream_count.lsyn"):
        assert (portable / example).is_file()
    for unit in ("tcp.cpp", "tcp_windows.hpp", "files.cpp", "files_windows.hpp", "tasks.cpp", "process_runner.cpp", "process_cost.cpp"):
        assert (root / "share/syntrel/compiler/runtime" / unit).is_file()
    assert (root / "share/syntrel/compiler/include/lang/data_profile.hpp").is_file()
    profile_src = work / "cost.lsyn"
    profile_app = work / "cost"
    profile_src.write_text("var a = [1]\na.append(2)\nassert a.length() == 2\n")
    run(cli, "build", "--data-cost", profile_src, profile_app)
    costs = run(profile_app).stderr
    assert b"AOT totals" in costs and b"list work: 112" in costs and b"cost.lsyn:2:1" in costs, costs
    obj = work / "cross.obj"
    emitted = run(cli, "emit-object", portable / "fixed_add.lsyn", "add", obj, "windows-x64", "--report")
    assert b"entry\tsyntrel_entry\n" in emitted.stdout and obj.read_bytes()[:2] == b"\x64\x86"
    frame = root / "share/syntrel/examples/edge/http/websocket/portable.lsyn"
    widths = run(cli, "prove", frame.parent / "wire.lsyn", "Header").stdout
    assert b"2, 4, 6, 8, 10 or 14 bytes" in widths and b"canonical extensions" in widths
    assert (root / "share/syntrel/compiler/portable/mips.cmake").is_file()
    targets = {line.split(b"\t")[0] for line in run(cli, "targets").stdout.splitlines()}
    for target, order in [(b"linux-mips", 2), (b"linux-mipsle", 1)]:
        if target in targets:
            emitted = run(cli, "emit-object", frame, "inspect", obj, target.decode(), "--report")
            assert b"entry\tsyntrel_entry_lists\n" in emitted.stdout
            assert obj.read_bytes()[:6] == b"\x7fELF\x01" + bytes([order])
    frame_obj = work / "frame.o"
    report = run(cli, "emit-object", frame, "inspect", frame_obj, "--report").stdout
    assert b"entry\tsyntrel_entry_lists\n" in report
    float_obj = work / "average.o"
    report = run(cli, "emit-object", portable / "floating.lsyn", "average", float_obj, "--report").stdout
    assert b"runtime\tfloat\n" in report
    run(cli, "check", portable / "average_cli.lsyn")
    task_obj = work / "trial.o"
    report = run(cli, "emit-object", portable / "task_borrow.lsyn", "trial", task_obj, "--report").stdout
    assert b"runtime\ttasks\n" in report and b"entry\tsyntrel_entry_values\n" in report
    build = work / "portable build"
    run(sys.argv[1], "-S", root / "share/syntrel/compiler/portable", "-B", build,
        f"-DSYNTREL_FRAME_OBJECT={frame_obj}", f"-DSYNTREL_FLOAT_OBJECT={float_obj}",
        f"-DSYNTREL_TASK_OBJECT={task_obj}")
    run(sys.argv[1], "--build", build, "-j2")
    assert b"limits OK" in run(build / "check_frame").stdout
    run(build / "check_float")
    run(build / "check_task_borrow")
    catalog = run(cli, "find", "--tsv").stdout.decode().splitlines()
    profiles = [line.split("\t")[2] for line in catalog if line.startswith("profile\t")]
    assert "examples/edge/src/coap.lsyn" in profiles
    for relative in profiles:
        assert (root / "share/syntrel" / relative).is_file(), relative
    assert b"from std.bytes import decode_uint_be" in run(cli, "find", "decode_uint_be").stdout
    assert b"from std.collections import Map" in run(cli, "find", "Map.put").stdout
    assert b"Option[Result[T, E]]" in run(cli, "find", "core.Option.transpose").stdout
    recipe = work / "recipe.lsyn"
    parser, = json.loads(run(cli, "find", "--json", "разобрать HTTP Range").stdout)["matches"]
    recipe.write_text(parser["example"], encoding="utf-8")
    run(cli, "start", recipe)
    delta, = json.loads(run(cli, "find", "--json", "--in", packet_checks, "delta").stdout)["matches"]
    assert "packet_edges" in delta["analysis"]["tests"] and "requires" in delta["declaration"]
    recipe.write_bytes(run(cli, "find", "--example", "убрать повторы из списка").stdout)
    assert b"from std.collections import unique" in recipe.read_bytes()
    run(cli, "start", recipe)
    recipe.write_bytes(run(cli, "find", "--example", "сгруппировать по ключу").stdout)
    assert b"from std.collections import group_by\n" in recipe.read_bytes()
    run(cli, "start", recipe)
    binary = work / "binary.lsyn"
    binary.write_text('from std import bytes, list\nassert list.collect(bytes.rsplit(b"a:b", b":")) == [b"b", b"a"]\n')
    for command in ("start", "start-jit"):
        run(cli, command, binary)
        assert run(cli, command, sample, stdin=data).stdout == expected
    starter = work / "First project"
    run(cli, "init", starter)
    assert run(cli, "start", starter).stdout == b"Hello, World!\n"
    tutorial = root / "share/syntrel/tutorial"
    assert (tutorial / "README.md").is_file()
    check_tutorial_links(tutorial)
    closures = "../examples/closures.lsyn"
    assert run(cli, "run", closures, "snapshot", "41", cwd=tutorial).stdout == b"42\n"
    assert run(cli, "run", closures, "report", "10", "[1, 2]", cwd=tutorial).stdout == b"[11, 12]\n"
    assert b"PROVED:" in run(cli, "prove", tutorial / "examples/numbers.lsyn", "clamp").stdout
    guide = (tutorial / "README.md").read_text(encoding="utf-8")
    offset = re.search(r"^```text\n(function end_offset.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    offset_source = work / "offset.lsyn"
    offset_source.write_text(offset, encoding="utf-8")
    assert b"joint affine partitions" in run(cli, "prove", offset_source, "end_offset").stdout
    offset_source.write_text(offset.replace("capacity - offset", "capacity"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, "prove", offset_source, "end_offset", status=1).stderr
    offset_source.write_text(offset.replace("length <= capacity - offset", "length + offset <= capacity"), encoding="utf-8")
    assert b"E_OVERFLOW" in run(cli, "prove", offset_source, "end_offset", status=1).stderr
    distance = re.search(r"^```text\n(function gap\(high: UInt.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    distance_source = work / "distance.lsyn"
    distance_source.write_text(distance, encoding="utf-8")
    assert b"PROVED:" in run(cli, "prove", distance_source, "distance").stdout
    distance_source.write_text(distance.replace("gap(b, a)", "gap(a, b)"), encoding="utf-8")
    failure = run(cli, "prove", distance_source, "distance", status=1).stderr
    assert b"(0, 1): E_PRECONDITION" in failure and b"called from:" in failure, failure
    repeat = re.search(r"^```text\n(function repeat_add\(x: Int.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    repeat_source = work / "repeat.lsyn"
    repeat_source.write_text(repeat, encoding="utf-8")
    assert b"PROVED:" in run(cli, "prove", repeat_source, "repeat_add").stdout
    repeat_source.write_text(repeat.replace("i < 4", "i < 5"), encoding="utf-8")
    assert b"(-1): E_POSTCONDITION" in run(cli, "prove", repeat_source, "repeat_add", status=1).stderr
    scale = re.search(r"^```text\n(function scale\(x: Int\) -> Int:\n    ensures result == 6 .*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    scale_source = work / "scale.lsyn"
    for bounds in ("4", "3, -1, -1"):
        scale_source.write_text(scale.replace("range(4)", f"range({bounds})"), encoding="utf-8")
        assert b"PROVED:" in run(cli, "prove", scale_source, "scale").stdout
    scale_source.write_text(scale.replace("range(4)", "range(5)"), encoding="utf-8")
    assert b"(-1): E_POSTCONDITION" in run(cli, "prove", scale_source, "scale", status=1).stderr
    bounded = re.search(r"^```text\n(function repeat\(n: Int, x: Int\).*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    bounded_source = work / "repeat_n.lsyn"
    bounded_source.write_text(bounded, encoding="utf-8")
    assert b"9 admitted of 9" in run(cli, "prove", bounded_source, "repeat").stdout
    bounded_source.write_text(bounded.replace("range(n)", "range(n + 1)"), encoding="utf-8")
    assert b"(0, -1): E_POSTCONDITION" in run(cli, "prove", bounded_source, "repeat", status=1).stderr
    bounded_source.write_text(bounded.replace(" and n <= 8", ""), encoding="utf-8")
    assert b"polynomial loop induction" in run(cli, "prove", bounded_source, "repeat").stdout
    series = re.search(r"^```text\n(function series\(n: Int\).*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    series_source = work / "series.lsyn"
    series_source.write_text(series, encoding="utf-8")
    assert b"polynomial loop induction" in run(cli, "prove", series_source, "series").stdout
    series_source.write_text(series.replace("total += i", "total += i + i * (i - 1)"), encoding="utf-8")
    assert b"(3): E_POSTCONDITION" in run(cli, "prove", series_source, "series", status=1).stderr
    assert b"E_POSTCONDITION" in run(cli, "run", series_source, "series", "3", status=1).stderr
    extracted = re.search(r"^```text\n(function add_index\(total: Int,.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    step_source = work / "series_step.lsyn"
    step_source.write_text(extracted, encoding="utf-8")
    assert b"polynomial loop induction" in run(cli, "prove", step_source, "series").stdout
    step_source.write_text(extracted.replace("i < n", "i + 1 < n"), encoding="utf-8")
    failure = run(cli, "prove", step_source, "series", status=1).stderr
    assert b"(1): E_PRECONDITION" in failure and b"called from:" in failure, failure
    interval = re.search(r"^```text\n(function repeat\(low: Int,.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    interval_source = work / "interval.lsyn"
    for variant in (interval, interval.replace("\n    requires high", " and high")):
        interval_source.write_text(variant, encoding="utf-8")
        assert b"polynomial loop induction" in run(cli, "prove", interval_source, "repeat").stdout
    interval_source.write_text(interval.replace("\n    requires high", " or high"), encoding="utf-8")
    failure = run(cli, "prove", interval_source, "repeat", status=1).stderr
    assert b"(1, 0, 1): E_POSTCONDITION" in failure, failure
    advance = re.search(r"^```text\n(function advance\(offset: UInt.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    advance_source = work / "advance.lsyn"
    args = ("18446744073709551614", "1", "18446744073709551615")
    advance_source.write_text(advance, encoding="utf-8")
    assert b"polynomial loop induction" in run(cli, "prove", advance_source, "advance").stdout
    assert run(cli, "run", advance_source, "advance", *args).stdout.strip() == args[-1].encode()
    advance_source.write_text(advance.replace("end += 1", "end += 2\n        end -= 1"), encoding="utf-8")
    failure = run(cli, "prove", advance_source, "advance", status=1).stderr
    assert b"(18446744073709551614, 1, 18446744073709551615): E_OVERFLOW" in failure, failure
    assert b"E_OVERFLOW" in run(cli, "run", advance_source, "advance", *args, status=1).stderr
    transfer = re.search(r"^```text\n(function transfer\(src: UInt.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    transfer_source = work / "transfer.lsyn"
    transfer_source.write_text(transfer, encoding="utf-8")
    assert b"polynomial loop induction" in run(cli, "prove", transfer_source, "transfer").stdout
    transfer_source.write_text(transfer.replace("read_pos += 1", "read_pos += 2"), encoding="utf-8")
    failure = run(cli, "prove", transfer_source, "transfer", status=1).stderr
    assert b"(0, 0, 2, 2, 2): E_ASSERT" in failure, failure
    assert b"E_ASSERT" in run(cli, "run", transfer_source, "transfer", "0", "0", "2", "2", "2", status=1).stderr
    copy_block = re.search(r"^```text\n(function copy_block\(source: Array.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    copy_source = work / "copy.lsyn"
    copy_source.write_text(copy_block, encoding="utf-8")
    assert b"array bounds" in run(cli, "prove", copy_source, "copy_block").stdout
    args = ("Array(1,2,3,4,5,6,7,8)", "Array(0,0,0,0,0,0,0,0,0,0,0,0)", "5", "9", "3")
    assert run(cli, "run", copy_source, "copy_block", *args).stdout.strip().endswith(b", 6, 7, 8)")
    copy_source.write_text(copy_block.replace("src + i]", "src + i + 1]"), encoding="utf-8")
    assert b"E_INDEX" in run(cli, "prove", copy_source, "copy_block", status=1).stderr
    checked = copy_block.replace("    return out", "        assert out[dst + i] == source[src + i]\n    return out")
    copy_source.write_text(checked, encoding="utf-8")
    assert b"and MIR contracts" in run(cli, "prove", copy_source, "copy_block").stdout
    whole = re.search(r"^```text\n(function copy_bytes\(source: Array.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    whole_source = work / "copy_bytes.lsyn"
    whole_source.write_text(whole, encoding="utf-8")
    assert b"and MIR contracts" in run(cli, "prove", whole_source, "copy_bytes").stdout
    whole_source.write_text(whole.replace("source[i]", "source[7 - i]"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, "prove", whole_source, "copy_bytes", status=1).stderr
    weave = re.search(r"^```text\n(function interleave\(left: Array.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    weave_source = work / "interleave.lsyn"
    weave_source.write_text(weave, encoding="utf-8")
    assert b"and MIR contracts" in run(cli, "prove", weave_source, "interleave").stdout
    woven = run(cli, "run", weave_source, "interleave", "Array(1,3,5,7)", "Array(2,4,6,8)")
    assert woven.stdout.strip().endswith(b"(1, 2, 3, 4, 5, 6, 7, 8)")
    even, odd = [line for line in weave.splitlines(keepends=True) if line.lstrip().startswith("out[")]
    weave_source.write_text(weave.replace(even + odd, odd + even), encoding="utf-8")
    assert b"and MIR contracts" in run(cli, "prove", weave_source, "interleave").stdout
    weave_source.write_text(weave.replace("] = right[i]", "] = left[i]"), encoding="utf-8")
    assert b"E_ASSERT" in run(cli, "prove", weave_source, "interleave", status=1).stderr
    within = re.search(r"^```text\n(from std import iter\n\nfunction copy_within\(data: Array.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    within_source = work / "copy_within.lsyn"
    within_source.write_text(within, encoding="utf-8")
    assert b"and MIR contracts" in run(cli, "prove", within_source, "copy_within").stdout
    move_cases = [(("0", "1", "5"), b"(1, 1, 2, 3, 4, 5)"),
                  (("1", "0", "5"), b"(2, 3, 4, 5, 6, 6)"),
                  (("6", "6", "0"), b"(1, 2, 3, 4, 5, 6)")]
    for move_args, expected_array in move_cases:
        moved = run(cli, "run", within_source, "copy_within", "Array(1,2,3,4,5,6)", *move_args)
        assert moved.stdout.strip().endswith(expected_array)
    within_source.write_text(within.replace("dst <= src", "dst >= src"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, "prove", within_source, "copy_within", status=1).stderr
    repeat = re.search(r"^```text\n(from std import iter\n\nfunction repeat_block\(data: Array.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    repeat_source = work / "repeat_block.lsyn"
    repeat_source.write_text(repeat, encoding="utf-8")
    assert b"and MIR contracts" in run(cli, "prove", repeat_source, "repeat_block").stdout
    repeat_input = "Array(1,2,3,4,5,6,7,8,9,10,11,12)"
    repeated = run(cli, "run", repeat_source, "repeat_block", repeat_input)
    assert repeated.stdout.strip().endswith(b"(1, 2, 3, 1, 2, 3, 1, 2, 3, 1, 2, 3)")
    repeat_source.write_text(repeat.replace("out[i]", "data[i]"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, "prove", repeat_source, "repeat_block", status=1).stderr
    repeat_source.write_text(repeat.replace("out[i]", "data[i % 3]"), encoding="utf-8")
    assert b"and MIR contracts" in run(cli, "prove", repeat_source, "repeat_block").stdout
    prefix_code = re.search(r"^```text\n(from std import iter\n\nfunction repeat_prefix\(data: Array.*?\n)^```$", guide, re.MULTILINE | re.DOTALL)[1]
    prefix_source = work / "repeat_prefix.lsyn"
    prefix_source.write_text(prefix_code, encoding="utf-8")
    assert b"and MIR contracts" in run(cli, "prove", prefix_source, "repeat_prefix").stdout
    prefix_result = run(cli, "run", prefix_source, "repeat_prefix", repeat_input, "5")
    assert prefix_result.stdout.strip().endswith(b"(1, 2, 3, 4, 5, 1, 2, 3, 4, 5, 1, 2)")
    prefix_source.write_text(prefix_code.replace("0 < period", "0 <= period"), encoding="utf-8")
    assert b"E_DIVIDE_ZERO" in run(cli, "prove", prefix_source, "repeat_prefix", status=1).stderr
    build_lesson = guide.split("### Как убрать повторный обход при сборке", 1)[1]
    entry_code = re.search(r"^```text\n(@entry\nfunction main\(\):.*?\n)^```$", build_lesson, re.MULTILINE | re.DOTALL)[1]
    prefix_app = work / "repeat_app"
    prefix_source.write_text(prefix_code + "\n" + entry_code, encoding="utf-8")
    build_args = ("build", "-O2", "--elide-proven", prefix_source, prefix_app)
    assert b"removed: 1" in run(cli, *build_args).stdout
    assert not run(prefix_app).stdout
    prefix_source.write_text(prefix_code.replace("out[i]", "data[i]") + "\n" + entry_code, encoding="utf-8")
    assert b"removed: 0" in run(cli, *build_args).stdout
    assert b"E_POSTCONDITION" in run(prefix_app, status=1).stderr
    absence = next(line for line in build_lesson.splitlines() if line.startswith("    ensures not iter.any("))
    alternate = re.sub(r"^    ensures iter\.all.*$", absence, prefix_code, flags=re.MULTILINE)
    assert alternate != prefix_code
    prefix_source.write_text(alternate + "\n" + entry_code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", prefix_source, "repeat_prefix").stdout
    assert b"removed: 1" in run(cli, *build_args).stdout
    assert not run(prefix_app).stdout
    place_lesson = guide.split("### Как доказать наличие значения", 1)[1]
    place_code = re.search(r"^```text\n(.*?)^```$", place_lesson, re.MULTILINE | re.DOTALL)[1]
    place_src = work / "place.lsyn"
    place_src.write_text(place_code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", place_src, "place").stdout
    assert b"removed: 1" in run(cli, "build", "-O2", "--elide-proven", place_src, prefix_app).stdout
    assert not run(prefix_app).stdout
    place_src.write_text(place_code.replace("    return out", "    out[pos] = 0\n    return out"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, "prove", place_src, "place", status=1).stderr
    window_lesson = guide.split("### Как порядок поиска влияет на безопасность", 1)[1]
    window_code = re.search(r"^```text\n(.*?)^```$", window_lesson, re.MULTILINE | re.DOTALL)[1]
    window_src = work / "window.lsyn"
    window_src.write_text(window_code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", window_src, "check_window").stdout
    assert b"removed: 0" in run(cli, "build", "--elide-proven", window_src, prefix_app).stdout
    assert not run(prefix_app).stdout
    window_src.write_text(window_code.replace("range(size)", "range(size, 0, -1)"), encoding="utf-8")
    assert b"(255): E_OVERFLOW" in run(cli, "prove", window_src, "check_window", status=1).stderr
    assert b"E_OVERFLOW" in run(cli, "start", window_src, status=1).stderr
    samples_lesson = guide.split("### Как проверить каждую вторую позицию", 1)[1]
    samples_code = re.search(r"^```text\n(.*?)^```$", samples_lesson, re.MULTILINE | re.DOTALL)[1]
    samples_src = work / "samples.lsyn"
    samples_src.write_text(samples_code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", samples_src, "sample_count").stdout
    assert b"removed: 2" in run(cli, "build", "--elide-proven", samples_src, prefix_app).stdout
    assert not run(prefix_app).stdout
    samples_src.write_text(samples_code.replace("result - 1", "result - 2"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, "prove", samples_src, "sample_count", status=1).stderr
    assert b"removed: 0" in run(cli, "build", "--elide-proven", samples_src, prefix_app).stdout
    assert b"E_POSTCONDITION" in run(prefix_app, status=1).stderr
    batches_lesson = guide.split("### Как учесть неполную группу", 1)[1]
    batches_code = re.search(r"^```text\n(.*?)^```$", batches_lesson, re.MULTILINE | re.DOTALL)[1]
    batches_src = work / "batches.lsyn"
    batches_src.write_text(batches_code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", batches_src, "batches").stdout
    build_batches = ("build", "--elide-proven", batches_src, prefix_app)
    assert b"removed: 1" in run(cli, *build_batches).stdout
    assert not run(prefix_app).stdout
    batches_src.write_text(batches_code.replace("n + 2", "n + 1"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, "prove", batches_src, "batches", status=1).stderr
    assert b"removed: 0" in run(cli, *build_batches).stdout
    assert b"E_POSTCONDITION" in run(prefix_app, status=1).stderr
    mirror_lesson = guide.split("### Как проверить встречное движение индексов", 1)[1]
    mirror_code = re.search(r"^```text\n(.*?)^```$", mirror_lesson, re.MULTILINE | re.DOTALL)[1]
    mirror_src = work / "mirror.lsyn"
    mirror_src.write_text(mirror_code, encoding="utf-8")
    prove_mirror = ("prove", mirror_src, "mirror_pairs")
    build_mirror = ("build", "--elide-proven", mirror_src, prefix_app)
    assert b"PROVED" in run(cli, *prove_mirror).stdout
    assert b"removed: 1" in run(cli, *build_mirror).stdout
    assert not run(prefix_app).stdout
    mirror_src.write_text(mirror_code.replace("left < right", "left <= right"), encoding="utf-8")
    assert b"(1): E_POSTCONDITION" in run(cli, *prove_mirror, status=1).stderr
    assert b"removed: 0" in run(cli, *build_mirror).stdout
    assert b"E_POSTCONDITION" in run(prefix_app, status=1).stderr
    mirror_src.write_text(mirror_code.replace("left < right", "left != right"), encoding="utf-8")
    assert b"E_PROOF_UNKNOWN" in run(cli, *prove_mirror, status=1).stderr
    assert b"removed: 0" in run(cli, *build_mirror).stdout
    join_lesson = guide.split("### Как проверить индексы по обе стороны от continue", 1)[1]
    join_code = re.search(r"^```text\n(.*?)^```$", join_lesson, re.MULTILINE | re.DOTALL)[1]
    join_src = work / "join_bytes.lsyn"
    join_src.write_text(join_code, encoding="utf-8")
    assert b"PROVED: array bounds" in run(cli, "prove", join_src, "join_bytes").stdout
    assert not run(cli, "start", join_src).stdout
    join_src.write_text(join_code.replace("i < left.length()", "i <= left.length()"), encoding="utf-8")
    assert b"E_INDEX" in run(cli, "prove", join_src, "join_bytes", status=1).stderr
    assert b"E_INDEX" in run(cli, "start", join_src, status=1).stderr
    order_lesson = guide.split("### Как доказать порядок байтов", 1)[1]
    clauses = re.search(r"^```text\n(.*?)^```$", order_lesson, re.MULTILINE | re.DOTALL)[1]
    ordered = "from std import iter\n\n" + join_code.replace("    var out:", clauses + "    var out:")
    join_src.write_text(ordered, encoding="utf-8")
    build_join = ("build", "--elide-proven", join_src, prefix_app)
    assert b"PROVED: array bounds and MIR contracts" in run(cli, "prove", join_src, "join_bytes").stdout
    assert b"removed: 2" in run(cli, *build_join).stdout
    assert not run(prefix_app).stdout
    join_src.write_text(ordered.replace("out[i] = left[i]", "out[i] = left[3 - i]"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, "prove", join_src, "join_bytes", status=1).stderr
    assert b"removed: 0" in run(cli, *build_join).stdout
    assert b"E_POSTCONDITION" in run(prefix_app, status=1).stderr
    shift_lesson = guide.split("### Как сдвинуть байты без потери данных", 1)[1]
    shift_code, forward_loop = re.findall(r"^```text\n(.*?)^```$", shift_lesson, re.MULTILINE | re.DOTALL)[:2]
    shift_src = work / "shift.lsyn"
    prove_shift = ("prove", shift_src, "shift")
    build_shift = ("build", "--elide-proven", shift_src, prefix_app)
    shift_src.write_text(shift_code, encoding="utf-8")
    assert b"PROVED" in run(cli, *prove_shift).stdout
    assert b"removed: 2" in run(cli, *build_shift).stdout
    assert not run(prefix_app).stdout
    forward = shift_code.replace("    for j in range(data.length(), 0, -1):\n        var i = j - 1\n", forward_loop)
    shift_src.write_text(forward, encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, *prove_shift, status=1).stderr
    assert b"removed: 0" in run(cli, *build_shift).stdout
    assert b"E_POSTCONDITION" in run(prefix_app, status=1).stderr
    disjoint = forward.replace("requires gap <=", "requires gap >= 6 and gap <=")
    disjoint = disjoint.replace("shift(data, 3)", "shift(data, 6)").replace("out[11] == 9", "out[11] == 6")
    shift_src.write_text(disjoint, encoding="utf-8")
    assert b"PROVED" in run(cli, *prove_shift).stdout
    assert not run(cli, "start", shift_src).stdout
    padded_lesson = guide.split("### Как заполнить освободившиеся байты", 1)[1]
    padded_code = re.search(r"^```text\n(.*?)^```$", padded_lesson, re.MULTILINE | re.DOTALL)[1]
    shift_src.write_text(padded_code, encoding="utf-8")
    assert b"PROVED" in run(cli, *prove_shift).stdout
    assert not run(cli, "start", shift_src).stdout
    assert b"removed: 2" in run(cli, *build_shift).stdout
    assert not run(prefix_app).stdout
    shift_src.write_text(padded_code.replace("out[i] = fill", "out[i] = 1"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, *prove_shift, status=1).stderr
    pad_lesson = guide.split("### Как проверить хвост буфера", 1)[1]
    pad_code = re.search(r"^```text\n(.*?)^```$", pad_lesson, re.MULTILINE | re.DOTALL)[1]
    pad_src = work / "pad.lsyn"
    pad_src.write_text(pad_code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", pad_src, "pad").stdout
    assert not run(cli, "start", pad_src).stdout
    assert b"removed: 2" in run(cli, "build", "--elide-proven", pad_src, prefix_app).stdout
    assert not run(prefix_app).stdout
    pad_src.write_text(pad_code.replace("array.fill(fill)", "array.fill(0)"), encoding="utf-8")
    assert not run(cli, "start", pad_src).stdout
    assert b"E_POSTCONDITION" in run(cli, "prove", pad_src, "pad", status=1).stderr
    terminator_lesson = guide.split("### Как оставить место для завершающего байта", 1)[1]
    store = re.search(r"^```text\n(.*?)^```$", terminator_lesson, re.MULTILINE | re.DOTALL)[1]
    explicit = pad_code.replace("    return out", store + "    return out")
    pad_src.write_text(explicit.replace("size <=", "size <"), encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", pad_src, "pad").stdout
    assert b"removed: 2" in run(cli, "build", "--elide-proven", pad_src, prefix_app).stdout
    assert not run(prefix_app).stdout
    pad_src.write_text(explicit, encoding="utf-8")
    assert b"E_INDEX" in run(cli, "prove", pad_src, "pad", status=1).stderr
    pack_lesson = guide.split("### Как упаковать данные в Bytes", 1)[1]
    pack_code = re.search(r"^```text\n(.*?)^```$", pack_lesson, re.MULTILINE | re.DOTALL)[1]
    pack_src = work / "pack.lsyn"
    pack_src.write_text(pack_code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", pack_src, "pack").stdout
    assert not run(cli, "start", pack_src).stdout
    assert b"removed: 2" in run(cli, "build", "--elide-proven", pack_src, prefix_app).stdout
    assert not run(prefix_app).stdout
    pack_src.write_text(pack_code.replace("array.fill(0)", "array.fill(255)"), encoding="utf-8")
    assert b'E_COUNTEREXAMPLE' in run(cli, "prove", pack_src, "pack", status=1).stderr
    pack_src.write_text(pack_code.replace("<= 12", "<= 13"), encoding="utf-8")
    assert b"E_INDEX" in run(cli, "prove", pack_src, "pack", status=1).stderr
    window_lesson = guide.split("### Как извлечь часть пакета", 1)[1]
    window_code = re.search(r"^```text\n(.*?)^```$", window_lesson, re.MULTILINE | re.DOTALL)[1]
    window_src = work / "window.lsyn"
    nested = window_code.replace("data[first:first + size]", "data[first:][:size]")
    for code in (window_code, nested):
        window_src.write_text(code, encoding="utf-8")
        assert b"PROVED" in run(cli, "prove", window_src, "window").stdout
        assert not run(cli, "start", window_src).stdout
        assert b"removed: 1" in run(cli, "build", "--elide-proven", window_src, prefix_app).stdout
        assert not run(prefix_app).stdout
    window_src.write_text(nested.replace("[:size]", "[:size][::-1]"), encoding="utf-8")
    assert b"E_POSTCONDITION" in run(cli, "prove", window_src, "window", status=1).stderr
    packet_lesson = guide.split("### Как проверить сборку пакета из частей", 1)[1]
    packet = re.search(r"^```text\n(.*?)^```$", packet_lesson, re.MULTILINE | re.DOTALL)[1]
    packet_src = work / "packet.lsyn"
    packet_src.write_text(packet, encoding="utf-8")
    for name in ("rejoin", "ack"):
        assert b"PROVED" in run(cli, "prove", packet_src, name).stdout
    assert not run(cli, "start", packet_src).stdout
    run(cli, "build", "-O2", packet_src, prefix_app)
    assert not run(prefix_app).stdout
    for name, old, new in (("rejoin", "data[:cut] + data[cut:]", "data[cut:] + data[:cut]"),
                           ("ack", "return request[:4]", "return request[1:5]")):
        packet_src.write_text(packet.replace(old, new), encoding="utf-8")
        assert b"E_POSTCONDITION" in run(cli, "prove", packet_src, name, status=1).stderr
    line_lesson = guide.split("### Как проверить начало и конец сообщения", 1)[1]
    line_code = re.search(r"^```text\n(.*?)^```$", line_lesson, re.MULTILINE | re.DOTALL)[1]
    line_src = work / "line.lsyn"
    line_src.write_text(line_code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", line_src, "payload").stdout
    assert not run(cli, "start", line_src).stdout
    assert b"removed: 1" in run(cli, "build", "--elide-proven", line_src, prefix_app).stdout
    assert not run(prefix_app).stdout
    line_src.write_text(line_code.replace(r'ends_with(b"\r\n")', 'ends_with(b"T ")'), encoding="utf-8")
    overlap = run(cli, "prove", line_src, "payload", status=1).stderr
    assert b'E_OVERFLOW' in overlap and b'b"GET "' in overlap
    join_lesson = guide.split("### Как проверить разделитель на стыке буферов", 1)[1]
    join_code = re.search(r"^```text\n(.*?)^```$", join_lesson, re.MULTILINE | re.DOTALL)[1]
    join_src = work / "join.lsyn"
    join_src.write_text(join_code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", join_src, "join").stdout
    assert not run(cli, "start", join_src).stdout
    assert b"removed: 2" in run(cli, "build", "--elide-proven", join_src, prefix_app).stdout
    assert not run(prefix_app).stdout
    join_src.write_text("".join(line for line in join_code.splitlines(True) if "requires not (" not in line), encoding="utf-8")
    assert not run(cli, "start", join_src).stdout
    assert rb'(b"\r", b"\n")' in run(cli, "prove", join_src, "join", status=1).stderr
    lesson = guide.split("### Как найти первый разделитель", 1)[1]
    code = re.search(r"^```text\n(.*?)^```$", lesson, re.MULTILINE | re.DOTALL)[1]
    boundary = work / "boundary.lsyn"
    boundary.write_text(code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", boundary, "boundary").stdout
    assert not run(cli, "start", boundary).stdout
    run(cli, "build", "-O2", boundary, prefix_app)
    assert not run(prefix_app).stdout
    weaker = "".join(line for line in code.splitlines(True) if "ends_with" not in line)
    boundary.write_text(weaker, encoding="utf-8")
    assert rb'(b"\r\n")' in run(cli, "prove", boundary, "boundary", status=1).stderr
    last = "".join(line for line in weaker.splitlines(True) if "contains" not in line)
    boundary.write_text(last.replace("line.find", "line.rfind"), encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", boundary, "boundary").stdout
    lesson = guide.split("### Как проверить разбор первой строки", 1)[1]
    code = re.search(r"^```text\n(.*?)^```$", lesson, re.MULTILINE | re.DOTALL)[1]
    line_src = work / "first_line.lsyn"
    line_src.write_text(code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", line_src, "first_line").stdout
    assert not run(cli, "start", line_src).stdout
    run(cli, "build", "-O2", line_src, prefix_app)
    assert not run(prefix_app).stdout
    short = "".join(line for line in code.splitlines(True) if not line.startswith("            assert "))
    line_src.write_text(short, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", line_src, "first_line").stdout
    line_src.write_text(short.replace("data[:i]", "data[:i + 2]"), encoding="utf-8")
    error = run(cli, "prove", line_src, "first_line", status=1).stderr
    assert rb'(b"\r\n")' in error and b"E_POSTCONDITION" in error
    lesson = guide.split("### Как проверить длины полей в записи", 1)[1]
    code = re.search(r"^```text\n(.*?)^```$", lesson, re.MULTILINE | re.DOTALL)[1]
    fields = work / "widths.lsyn"
    fields.write_text(code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", fields, "widths").stdout
    assert not run(cli, "start", fields).stdout
    assert b"removed: 1" in run(cli, "build", "-O2", "--elide-proven", fields, prefix_app).stdout
    assert not run(prefix_app).stdout
    fields.write_text(code.replace("i - lo", "i"), encoding="utf-8")
    error = run(cli, "prove", fields, "widths", status=1).stderr
    assert b"E_POSTCONDITION" in error and rb'\x00' * 32 in error
    lesson = guide.split("### Как проверить цикл с переменным шагом", 1)[1]
    code = re.search(r"^```text\n(.*?)^```$", lesson, re.MULTILINE | re.DOTALL)[1]
    lines = work / "lines.lsyn"
    lines.write_text(code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", lines, "count_lines").stdout
    assert not run(cli, "start", lines).stdout
    run(cli, "build", "-O2", lines, prefix_app)
    assert not run(prefix_app).stdout
    lines.write_text(code.replace("count + 1", "count + 2"), encoding="utf-8")
    error = run(cli, "prove", lines, "count_lines", status=1).stderr
    assert rb'(b"\r\n")' in error and b"E_POSTCONDITION" in error
    lines.write_text(code.replace("start = i + 2", "start = i"), encoding="utf-8")
    assert b"E_PROOF_UNKNOWN" in run(cli, "prove", lines, "count_lines", status=1).stderr
    lesson = guide.split("### Как сохранить остаток после последней строки", 1)[1]
    code = re.search(r"^```text\n(.*?)^```$", lesson, re.MULTILINE | re.DOTALL)[1]
    rest = work / "remainder.lsyn"
    for action in ("break", "return data[start:]"):
        version = code.replace("break", action)
        rest.write_text(version, encoding="utf-8")
        assert b"PROVED" in run(cli, "prove", rest, "remainder").stdout
        assert not run(cli, "start", rest).stdout
        run(cli, "build", "-O2", rest, prefix_app)
        assert not run(prefix_app).stdout
        rest.write_text(version.replace("<= data.byte_length()", "== 0"), encoding="utf-8")
        error = run(cli, "prove", rest, "remainder", status=1).stderr
        assert b"E_POSTCONDITION" in error and rb'(b"\x00")' in error
    lesson = guide.split("### Как проверить разбор полей внутри строк", 1)[1]
    code = re.search(r"^```text\n(.*?)^```$", lesson, re.MULTILINE | re.DOTALL)[1]
    records = work / "records.lsyn"
    records.write_text(code, encoding="utf-8")
    assert b"PROVED" in run(cli, "prove", records, "count_records").stdout
    assert not run(cli, "start", records).stdout
    run(cli, "build", "-O2", records, prefix_app)
    assert not run(prefix_app).stdout
    records.write_text(code.replace("sep + 1", "sep + 2"), encoding="utf-8")
    error = run(cli, "prove", records, "count_records", status=1).stderr
    assert rb'(b":\r\n")' in error and b"E_ASSERT" in error
    for title, name, function, count, old, new, detail in [
        ("Как проверить две маски", "lanes", "lanes", 0,
         "0x00ff00ff", "0x00ff00fe", b"(1): E_POSTCONDITION"),
        ("Как проверить сгенерированный кодек", "codec", "packet", 1,
         "frame_Header(body, tag)", "frame_Header(body, 0)", b'(1, b""): E_POSTCONDITION'),
        ("Как упаковать тег и длину в один байт", "packed", "packet", 1,
         "<< 5", "<< 4", b'(1, b""): E_POSTCONDITION'),
        ("Как записать поле и проверить весь пакет", "tagged", "packet", 1,
         "to_be_bytes", "to_le_bytes", b'(1, b""): E_POSTCONDITION'),
        ("Как прочитать многобайтовое поле", "field", "field", 0,
         ">= 2", ">= 3", b"E_ASSERT"),
        ("Как прочитать длину из первого байта", "payload", "payload", 1,
         "offset - 1", "offset", rb'(b"\x02a", 0): E_INDEX'),
        ("Как проверить каждую ячейку таблицы", "grid", "grid", 1,
         "row * 10", "row * 11", b"E_POSTCONDITION"),
        ("Как заполнить таблицу с последней строки", "reverse_grid", "grid", 2,
         "cols <= 4", "cols <= 5", b"(5): E_INDEX"),
        ("Как проверить максимум внутри диапазона", "weights", "weights", 1,
         "<= 20", "<= 19", b"(10): E_POSTCONDITION"),
        ("Как проверить квадраты расстояний", "distances", "distances", 2,
         "delta * delta", "delta * delta + 1", b"(0): E_POSTCONDITION"),
        ("Как учесть две опорные точки", "scores", "scores", 2,
         "a * a + b * b", "a * a + b * b + 1", b"(0, 0): E_POSTCONDITION"),
    ]:
        lesson = guide.split("### " + title, 1)[1].split("\n### ", 1)[0]
        code = re.search(r"^```text\n(.*?)^```$", lesson, re.MULTILINE | re.DOTALL)[1]
        source = work / (name + ".lsyn")
        source.write_text(code, encoding="utf-8")
        if name == "codec":
            record = re.findall(r"^```text\n(.*?)^```$", lesson, re.MULTILINE | re.DOTALL)[1]
            code = code.replace("function packet(", record + "\nfunction packet(", 1)
            source.write_text(code, encoding="utf-8")
            record_proof = run(cli, "prove", source, "Record").stdout
            assert b"length overflow" in record_proof and b"arbitrary input bytes" in record_proof
            wire_proof = run(cli, "prove", source, "Wire").stdout
            assert b"Wire (1 byte + payload)" in wire_proof and b"arbitrary input bytes" in wire_proof
            assert b"BinaryHeader Header (1 byte)" in run(cli, "prove", source, "Header").stdout
        assert b"PROVED" in run(cli, "prove", source, function).stdout
        assert not run(cli, "start", source).stdout
        output = run(cli, "build", "-O2", "--elide-proven", source, prefix_app).stdout
        assert f"removed: {count}".encode() in output
        assert not run(prefix_app).stdout
        assert code.count(old) == 1
        source.write_text(code.replace(old, new), encoding="utf-8")
        error = run(cli, "prove", source, function, status=1).stderr
        assert b"E_COUNTEREXAMPLE" in error and detail in error
    assert run(cli, "start", tutorial / "examples/resolve.lsyn", "https://a/b/c", "../x").stdout == b"https://a/x\n"
    for example in ("edge/src/main.lsyn", "edge/src/worker.lsyn", "kv/src/main.lsyn",
                    "file_sizes.lsyn", "tcp_append.lsyn", "tcp_replace.lsyn"):
        run(cli, "check", sample.parent / example)
    edge = sample.parent / "edge/src"
    generator = edge.parent / "http/contract/generate.lsyn"
    assert run(cli, "start", generator).stdout == (edge / "http1_request.lsyn").read_bytes()
    for entry in ("h2_local.lsyn", "ws_local.lsyn", "ws_commands.lsyn", "ws_protocols.lsyn", "ws_coap.lsyn"):
        run(cli, "check", "--package", edge / "package.nlpkg", edge / entry)
    standards = sample.parent / "protocol/standards"
    assert b"conditional presence" in run(cli, "prove", standards / "dns.lsyn", "LabelHead").stdout
    assert b"4 payloads" in run(cli, "prove", standards / "arp.lsyn", "Packet").stdout
    assert b"arbitrary input bytes" in run(cli, "prove", standards / "socks.lsyn", "Selection").stdout
    assert b"arbitrary input bytes" in run(cli, "prove", standards / "udp.lsyn", "Datagram").stdout
    assert b"ethernet.lsyn" in run(cli, "find", "--tsv", "Ethernet", "II").stdout
    assert b"ethernet.lsyn" in run(cli, "find", "--tsv", "QinQ").stdout
    assert len(run(cli, "start", standards / "lan_check.lsyn").stdout) == 1152
    assert run(cli, "start", standards / "ethernet_check.lsyn").stdout[-4:] == bytes.fromhex("4c2d158d")
    assert run(cli, "start", standards / "sizes_check.lsyn").stdout[:14] == bytes.fromhex("ffffffffffff0200000000010806")
    assert run(cli, "start", standards / "sdp_profile.lsyn").stdout == (standards / "sdp_line.lsyn").read_bytes()
    assert run(cli, "start", standards / "sdp_check.lsyn").stdout == b"ok\n"
    assert run(cli, "start", standards / "rtsp_profile.lsyn").stdout == (standards / "rtsp_fields.lsyn").read_bytes()
    assert run(cli, "start", standards / "rtsp_check.lsyn").stdout.startswith(b"OPTIONS * RTSP/2.0\r\n")
    packet = run(cli, "start", standards / "paths_check.lsyn").stdout
    assert packet[8:24] == bytes.fromhex("20010db8000000000000000000000001")
    reference = sample.parent / "edge/http/reference"
    assert run(cli, "start", reference / "range_profile.lsyn").stdout == (reference / "range_fields.lsyn").read_bytes()
    assert run(cli, "start", reference / "response_profile.lsyn").stdout == (reference / "response_fields.lsyn").read_bytes()
    run(cli, "build", reference / "client.lsyn", work / "edge-client")
    rows = run(cli, "start", sample.parent / "row_totals.lsyn", stdin=b"1||2\n4|x\n\n0|-7\n", status=2)
    assert rows.stdout == b"1: 3 (2)\n4: -7 (2)\n" and rows.stderr == b"2: InvalidSyntax\n", rows
    for folder in (tutorial / "examples", tutorial / "examples/weather"):
        assert b"3 passed, 0 failed" in run(cli, "test", cwd=folder).stdout
    assert b"3 passed, 0 failed" in run(cli, "test", "--aot", tutorial / "examples/stats_test.lsyn").stdout
    assert run(cli, "start", tutorial / "examples/report.lsyn", "12", "-4").stdout.decode() == "Среднее: 8/2\n"
    window = work / "window"
    run(cli, "build", sample.with_name("line_window.lsyn"), window)
    assert run(window, "1", "1", stdin=b"skip\nkeep\nlast\n").stdout == b"keep\n"
    summary = work / "summary"
    run(cli, "build", sample.with_name("ctest_summary.lsyn"), summary)
    assert run(summary, stdin=b"1/1 Test #1: sample ... Passed 0.25 sec\n").stdout == (
        b'{"passed":1,"failed":0,"skipped":0,"slowest":"sample","centiseconds":25}\n')
    exe = work / "pilot"
    run(cli, "build", sample, exe)
    assert run(exe, stdin=data).stdout == expected
    timed = work / "timed"
    run(cli, "build", "--wall-ms", "5000", sample, timed)
    assert run(timed, stdin=data).stdout == expected
    session = run(cli, "build", "--session", sample, exe, stdin=b":resources\n\n:resources\n:quit\n")
    reports = [json.loads(line) for line in session.stdout.splitlines() if line.startswith(b"{")]
    assert len(reports) == 2 and reports[0]["published_bytes"] == exe.stat().st_size, reports
    if (root / "libexec/syntrel/ld64.lld").is_file():
        assert reports[0]["transport"] == "pipe" and reports[1]["published_bytes"] == 0, reports
    assert run(exe, stdin=data).stdout == expected
    bundle = work / "two profiles"
    run(cli, "build-bundle", bundle, f"summary={sample}")
    assert run(bundle / "run", "summary", stdin=data).stdout == expected

    if sys.platform == "darwin":
        original = exe.read_bytes()
        env["SDKROOT"] = str(work / "missing macOS SDK")
        try:
            assert b"E_TOOLCHAIN" in run(cli, "build", sample, exe, status=1).stderr
            assert exe.read_bytes() == original
            assert run(cli, "start", sample, stdin=data).stdout == expected
        finally:
            del env["SDKROOT"]
    # A missing SDK archive must never be replaced with a build-tree or cwd copy.
    launcher = archives / "liblang_process_launcher.a"
    decoy = work / launcher.name
    original = exe.read_bytes()
    env["XDG_CACHE_HOME"] = str(work / "native-cache")
    cached_tests = [cli, "test", "--cached", "--aot", tutorial / "examples/stats_test.lsyn"]
    assert b"3 passed" in run(*cached_tests).stdout
    repeat = run(*cached_tests)
    # Toolchains without complete link reports deliberately run cold.
    assert b"3 reused" in repeat.stdout or b"3 passed" in repeat.stdout, repeat
    launcher.rename(decoy)
    try:
        assert b"E_TOOLCHAIN" in run(*cached_tests, status=1).stderr
        failure = run(cli, "build", sample, exe, status=1)
        assert b"E_TOOLCHAIN" in failure.stderr and str(launcher.resolve()).encode() in failure.stderr, failure.stderr
        assert exe.read_bytes() == original
    finally:
        decoy.rename(launcher)
    assert b"3 passed" in run(*cached_tests).stdout
    # The application and its generated components must work after removing
    # access to the SDK through every path used for compilation.
    offline = work / "offline"
    root.rename(offline)
    try:
        assert run(exe, stdin=data).stdout == expected
        assert run(bundle / "run", "summary", stdin=data).stdout == expected
    finally:
        offline.rename(root)


def mixed_release(root, work):
    # Simulate packaging mistakes even when the file inventory has been
    # regenerated. Use the actual installed CLI for the activation probe.
    package = runpy.run_path(str(PACKAGER))
    metadata = root / "share/syntrel/sdk.json"
    original = metadata.read_text()
    home = work / "selection"
    candidate = work / "candidate"
    shutil.copytree(root, candidate)

    def seal(directory, release, revision=2):
        data = {"format": revision, "files": package["inventory"](directory)}
        if revision == 2:
            data["release"] = release
        (directory / "manifest.json").write_text(json.dumps(data))

    def publish(directory, info):
        (directory / "share/syntrel/sdk.json").write_text(json.dumps(
            dict(info, architectures=[os.uname().machine])))
        seal(directory, info)

    def reject(message):
        try:
            package["switch"](home, candidate)
        except ValueError as error:
            assert message in str(error), error
        else:
            raise AssertionError("mixed SDK was selected")
        assert (home / "current").resolve() == root

    publish(root, json.loads(original))
    package["switch"](home, root)
    for field, key in (("abi_versions", "process"), ("formats", "package_lock")):
        wrong = json.loads(original)
        wrong[field][key] += 1
        publish(candidate, wrong)
        package["verify"](candidate)  # Consistent on disk, different in the CLI.
        reject("compiler and SDK")
    info = json.loads(original)
    publish(candidate, info)
    seal(candidate, dict(info, version="9.9.9"))
    reject("manifest and SDK")
    seal(candidate, info, revision=1)
    reject("requires manifest format 2")
    for path in ("include/lang/process_abi.h", "share/syntrel/stdlib/std/json.lsyn"):
        file = candidate / path
        saved = file.read_bytes()
        file.write_bytes(saved + b"\n")
        seal(candidate, info)
        reject("compiler inputs")
        file.write_bytes(saved)
    publish(candidate, info)
    package["switch"](home, candidate)
    assert (home / "current").resolve() == candidate
    package["switch"](home, None)
    assert (home / "current").resolve() == root


def archive_roundtrip(root):
    package = runpy.run_path(str(PACKAGER))
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp).resolve()
        archive = work / "Syntrel SDK.tar.gz"
        home = work / "new user"
        subprocess.run([sys.executable, PACKAGER, "--archive", archive, root], check=True)
        subprocess.run([sys.executable, PACKAGER, "--install", archive, "--sha256",
                        package["file_digest"](archive), home], check=True)
        archive.unlink()
        current = home / "current"
        installed = current.resolve(strict=True)
        assert home in installed.parents
        manifest = (root / "manifest.json").read_bytes()
        assert (installed / "manifest.json").read_bytes() == manifest
        # Follow the README through the user's current selection. Editing the
        # original example would invalidate the SDK on the next update.
        cli = current / "bin/syntrel"
        hello = work / "hello.lsyn"
        shutil.copyfile(current / "share/syntrel/tutorial/examples/hello.lsyn", hello)
        subprocess.run([cli, "check", hello], cwd=work, check=True, timeout=60)
        for name in ("Мир", "Анна"):
            if name != "Мир":
                hello.write_text(hello.read_text(encoding="utf-8").replace("Мир", name), encoding="utf-8")
            output = subprocess.check_output([cli, "start", hello], cwd=work, timeout=60)
            assert output.decode() == f"Привет, {name}!\n", output
        smoke(installed, work)
        package["verify"](installed)
        assert (installed / "manifest.json").read_bytes() == manifest


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp).resolve()
        source = work / "install"
        target = work / "moved SDK"
        cmd = [sys.argv[1], "--install", sys.argv[2], "--component", "SDK", "--prefix", source]
        if len(sys.argv)>3 and sys.argv[3]:
            cmd.extend(["--config", sys.argv[3]])
        subprocess.run(cmd, check=True, timeout=45)
        source.rename(target)
        smoke(target, work)
        mixed_release(target, work)
        archive_roundtrip(target)
