"""Generate a balanced multi-module call tree and test incremental builds."""
from pathlib import Path
import argparse
import json
import runpy
import subprocess
import tempfile
import time

bench = runpy.run_path(str(Path(__file__).with_name("benchmark-session.py")))


def graph(root, modules, width, shared):
    if shared:
        (root / "common.lang").write_text("module common\npublic function bias() -> UInt[32]:\n    return 40\n")
    for i in range(modules):
        lines = [f"module node_{i}"]
        children = [2*i+1, 2*i+2]
        terms = []
        for child in children:
            if child < modules:
                lines.append(f"import node_{child} as child_{child}")
                terms.append(f"child_{child}.total()")
        if shared and not terms:
            lines.append("from common import bias")
            terms.append("bias()")
        for j in range(width):
            terms.append(f"item_{j}()")
            lines.append(f"function item_{j}() -> UInt[32]:\n    return {1000+i*width+j}")
        lines.append("public function total() -> UInt[32]:\n    return " + " + ".join(terms))
        (root / f"node_{i}.lang").write_text("\n\n".join(lines)+"\n")
    main = root / "main.lang"
    main.write_text(bench["MAIN"].replace("from worker import value", "from node_0 import total")
                    .replace("value(7)", "total()"))
    return main


def measure(cli, modules, width, budget, edits, require_partial, shared, require_elastic, with_resources):
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        main = graph(root, modules, width, shared)
        count = modules*(width+1)+2+int(shared)
        expected = sum(range(1000, 1000+modules*width))
        if shared:
            expected += 40*((modules+1)//2)
        if require_elastic:
            # Size the test from actual HIR/MIR charges, including platform-specific
            # capacities and paths. A fixed half split cannot hold these queries.
            probe = subprocess.run([cli, "check", "--session", main], input="\n:quit\n", text=True,
                                   capture_output=True, timeout=30, check=True)
            rows = list(bench["CHECK"].finditer(probe.stdout))
            assert len(rows) == 2 and int(rows[-1][2]) == count, probe.stdout
            budget = int(rows[-1][4])*3//2
            print("adaptive test budget", budget, flush=True)
        binary, clean = root / "app", root / "clean"
        with subprocess.Popen([cli, "build", "--session", "--cache-bytes", str(budget), main, binary],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True) as proc:
            try:
                request = 0

                def build(label, command=""):
                    nonlocal request
                    request += 1
                    before = time.monotonic()
                    if label != "initial":
                        proc.stdin.write(command+"\n")
                        proc.stdin.flush()
                    line = proc.stdout.readline()
                    obj = bench["OBJECT"].fullmatch(line.strip())
                    assert obj, line
                    sem = bench["CHECK"].fullmatch(proc.stdout.readline().strip())
                    assert sem
                    reasons = [proc.stdout.readline() for _ in range(int(sem[3]))]
                    assert all(reason.startswith("  ") for reason in reasons)
                    elapsed = round(1000*(time.monotonic()-before), 1)
                    assert int(sem[1]) == count == int(obj[4])+int(obj[5]), (obj,sem,count)
                    assert int(obj[3]) <= budget//2 and int(sem[4])+int(obj[3]) <= budget, (obj[0], sem[0], budget)
                    if require_elastic:
                        misses = count if label in ("initial", "reset") else (0 if label == "repeat" else 1)
                        if label == "shared-effects":
                            leaves = (modules+1)//2
                            misses = leaves+1
                            assert sum("consulted signature changed" in reason for reason in reasons) == leaves, reasons
                        else:
                            assert int(obj[5]) == misses, (label, obj[0])
                        assert int(sem[4]) > budget//2 and int(sem[3]) == misses, (label, sem[0])
                    assert not list(root.glob(".new-lang-link*"))
                    print(label, elapsed, line.strip(), sem[0], flush=True)
                    if with_resources:
                        info = bench["resources"](proc)
                        bench["check_resources"](info, request, int(sem[4]), obj.groups(), binary)
                        print(json.dumps(dict(step=label, **info)), flush=True)
                    bench["observe"](binary, expected % 251)
                    return obj

                build("initial")
                for i in range(edits):
                    leaf = modules-1-i % ((modules+1)//2)
                    path = root / f"node_{leaf}.lang"
                    value = 1000+leaf*width
                    current = value+10*(i//((modules+1)//2))
                    text = path.read_text()
                    changed = text.replace(f"return {current}\n", f"return {current+10}\n", 1)
                    assert text != changed
                    path.write_text(changed)
                    expected += 10
                    edited = build(f"edit-{i}")
                    if require_partial:
                        assert 0 < int(edited[4]) < count-1 and edited[2] == "linked"
                if shared:
                    common = root / "common.lang"
                    common.write_text(common.read_text().replace("return 40", "return 41"))
                    expected += (modules+1)//2
                    build("shared-edit")
                    common.write_text(common.read_text().replace("    return 41", "    effects []\n    return 41"))
                    build("shared-effects")
                old = bench["signature"](binary)
                repeat = build("repeat")
                if repeat[2] == "unchanged":
                    assert bench["signature"](binary) == old and repeat[6] == "none"
                if require_partial:
                    assert repeat[2] == "unchanged" and int(repeat[5]) == 0
                    assert build("limits", ":steps 2000000")[2] == "linked"
                    binary.unlink()
                    assert build("restore")[2] == "linked"
                    assert int(build("reset", ":reset")[5]) == count
                if require_elastic:
                    build("reset", ":reset")
                subprocess.run([cli, "build", main, clean], timeout=60, check=True)
                bench["observe"](clean, expected % 251)
                proc.communicate(":quit\n", timeout=10)
                assert proc.returncode == 0
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", default="build/compiler/new-lang")
    parser.add_argument("--modules", type=int, default=63)
    parser.add_argument("--width", type=int, default=8)
    parser.add_argument("--edits", type=int, default=3)
    parser.add_argument("--cache-bytes", type=int, default=262144)
    parser.add_argument("--shared", action="store_true", help="import a common function in every leaf")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--require-partial", action="store_true")
    mode.add_argument("--require-elastic", action="store_true", help="derive budget from a semantic cache probe")
    parser.add_argument("--resources", action="store_true")
    args = parser.parse_args()
    if min(args.modules, args.width, args.edits) < 1 or args.cache_bytes < 0:
        parser.error("modules, width and edits must be positive, cache size must be nonnegative")
    if args.modules+1+int(args.shared) > 128:
        parser.error("the entry, worker modules and optional shared dependency must fit in 128 modules")
    measure(args.cli, args.modules, args.width, args.cache_bytes, args.edits, args.require_partial, args.shared, args.require_elastic, args.resources)
