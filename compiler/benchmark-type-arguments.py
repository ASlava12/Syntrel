"""Measure warm 'check --session' calls with repeated explicit type arguments."""
import argparse
from pathlib import Path
import statistics
import subprocess
import tempfile
from threading import Timer
import time


def examples(root):
    wide = "(" + "Int, " * 16383 + "Int)"
    definitions = f"type Wide = {wide}\nfunction value[T]() -> Int:\n    return 7\n"
    body = "    ignore value::[Wide]()\n"
    main = root / "main.lsyn"
    for count in (1, 32):
        main.write_text(definitions + "function caller():\n" + body * count)
        yield f"body-{count}", main, 2, None
    main.write_text(definitions + "".join(f"function caller{i}() -> Int:\n    return value::[Wide]()\n"
                                           for i in range(32)))
    yield "callers-32", main, 33, None
    (root / "common.lsyn").write_text("public " + definitions.replace("function value", "public function value"))
    for name in ("left", "right"):
        (root / f"{name}.lsyn").write_text(
            f"from common import Wide, value\npublic function {name}():\n" + body * 16)
    main.write_text("from left import left\nfrom right import right\nfunction main():\n    left()\n    right()\n")
    yield "modules-2x16", main, 4, None

    for count, aliases in ((32, False), (32, True), (96, False)):
        def worker(index, delta):
            label = f"Row{index}" if aliases else "Wide"
            rename = f" as {label}" if aliases else ""
            change = f" + {delta}" if index == 0 else ""
            (root / f"part{index}.lsyn").write_text(
                f"from common import Wide{rename}, value\npublic function work{index}() -> Int:\n"
                f"    return value::[{label}](){change}\n")
        for i in range(count):
            worker(i, 0)
        main.write_text("".join(f"from part{i} import work{i}\n" for i in range(count))
                        + "function main():\n"
                        + "".join(f"    ignore work{i}()\n" for i in range(count)))
        label = "aliases" if aliases else "modules"
        def edit_body(delta):
            worker(0, delta)
            return 1
        yield f"edit-{label}-{count}", main, count + 2, edit_body

    # Keep the 96 imports in main. Only a subset of the modules depends
    # on the edited type, and they all call the same specialization.
    variants = [
        f"public type Wide = {wide[:-4]}{last})\npublic type Stable = (Int, Bool)\n"
        "public function value[T]() -> Int:\n    return 7\n"
        for last in ("Bool", "Text")
    ]
    for affected in (1, 8, 48):
        for i in range(96):
            item = "Wide" if i < affected else "Stable"
            (root / f"part{i}.lsyn").write_text(
                f"from common import {item} as Row, value\npublic function work{i}() -> Int:\n"
                "    return value::[Row]()\n")

        def edit_type(delta):
            (root / "common.lsyn").write_text(variants[delta])
            return affected + 1
        yield f"edit-type-{affected}", main, 99, edit_type


def median_ms(cli, source, functions, edit):
    samples = []
    if edit:
        edit(0)
    with subprocess.Popen([cli, "check", "--session", source], text=True, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        timer = Timer(120, proc.kill)
        timer.start()
        try:
            for i in range(24):
                checked = edit(i % 2) if i and edit else 0
                start = time.perf_counter_ns()
                if i:
                    proc.stdin.write("\n")
                    proc.stdin.flush()
                for line in proc.stdout:
                    if line.startswith("error["):
                        raise RuntimeError(line)
                    if line.startswith("OK:"):
                        break
                else:
                    raise RuntimeError("session closed before reporting a result")
                elapsed = time.perf_counter_ns() - start
                if i >= 3:
                    if not line.startswith(f"OK: {functions} functions, {functions-checked} reused, {checked} checked,"):
                        raise RuntimeError(line)
                    samples.append(elapsed / 1e6)
            proc.stdin.write(":quit\n")
            proc.stdin.flush()
            if proc.wait(timeout=10):
                raise RuntimeError("session failed")
        finally:
            timer.cancel()
            if proc.poll() is None:
                proc.kill()
    return statistics.median(samples)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compilers", nargs="+", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        for case, source, count, edit in examples(Path(work)):
            for compiler in args.compilers:
                print(case, compiler, f"{median_ms(compiler.resolve(), source, count, edit):.2f} ms", flush=True)
