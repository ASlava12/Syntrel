"""Drive one CLI session while changing its output between requests."""
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile


def main():
    cli = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
        root = Path(work).resolve()
        source = root / "example.lsyn"
        output = root / "program"
        source.write_text("""function code() -> ExitStatus:
    return ExitStatus(7)

@entry
function main() -> ExitStatus:
    return code()
""")
        process = subprocess.Popen(
            [cli, "build", "--session", source, output],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True,
        )

        idle_fds = None

        def build(expected, command="", result=7, counts=None, diagnostic=None):
            nonlocal idle_fds
            if command is not None:
                process.stdin.write(command + "\n")
                process.stdin.flush()
            for line in process.stdout:
                if line.startswith("error["):
                    raise AssertionError(line)
                if line.startswith("AOT object "):
                    if "executable unchanged" in line and "linker input: none" not in line:
                        raise AssertionError(line)
                    if len(sys.argv)>3 and "executable linked" in line and "linker input: "+sys.argv[3] not in line:
                        raise AssertionError(line)
                    if counts is not None:
                        stats = "functions: {} reused, {} generated".format(*counts)
                        if stats not in line:
                            raise AssertionError(line)
                    if expected not in line:
                        raise AssertionError(line)
                    break
            else:
                raise AssertionError("Session exited without a build result")
            process.stdin.write(":resources\n")
            process.stdin.flush()
            info = json.loads(next(row for row in process.stdout if row.startswith("{")))
            if "executable linked" in line:
                if len(sys.argv)>3 and sys.argv[3]=="pipe" and info["report_transport"]!="pipe":
                    raise AssertionError(info)
                if not info["report_bytes"] or info["published_bytes"]!=output.stat().st_size:
                    raise AssertionError(info)
            elif info["report_transport"]!="none" or info["report_bytes"] or info["published_bytes"]:
                raise AssertionError(info)
            if idle_fds is None:
                idle_fds = info["open_fds"]
            if idle_fds is not None and info["open_fds"] is not None and info["open_fds"]>idle_fds:
                raise AssertionError(("possible descriptor leak", idle_fds, info))
            run = subprocess.run([output], capture_output=True, text=True)
            if diagnostic and diagnostic not in run.stderr:
                raise AssertionError(run.stderr)
            if output.is_symlink() or run.returncode != result:
                raise AssertionError("Output was not restored")
            if list(root.glob(".syntrel-link*")):
                raise AssertionError("Temporary link directory survived publication")

        def signature():
            info = output.stat()
            return info.st_ino, info.st_mtime_ns, info.st_ctime_ns

        try:
            build("generated, executable linked", None)
            old = signature()
            build("reused, executable unchanged")
            if signature() != old:
                raise AssertionError("An unchanged executable was rewritten")
            for level in ("-O0", "-O2"):
                build("generated, executable linked", ":opt "+level, counts=(0, 2))
                old = signature()
                build("reused, executable unchanged", ":opt "+level, counts=(2, 0))
                if signature() != old:
                    raise AssertionError("Re-selecting the same optimization rewrote the binary")
            # In-place modification with unchanged length, inode and mtime.
            original = output.stat()
            with output.open("r+b") as file:
                file.seek(-1, os.SEEK_END)
                value = file.read(1)[0]
                file.seek(-1, os.SEEK_END)
                file.write(bytes([value ^ 1]))
            os.utime(output, ns=(original.st_atime_ns, original.st_mtime_ns))
            build("reused, executable linked")
            output.chmod(stat.S_IRUSR | stat.S_IWUSR)
            build("reused, executable linked")
            output.unlink()
            build("reused, executable linked")
            other = root / "other"
            output.rename(other)
            output.symlink_to(other)
            build("reused, executable linked")
            if subprocess.run([other]).returncode != 7:
                raise AssertionError("Publication modified a symlink target")
            source.write_text(source.read_text().replace("ExitStatus(7)", "ExitStatus(8)"))
            build("generated, executable linked", result=8, counts=(1, 1))
            build("reused, executable unchanged", result=8)
            build("generated, executable linked", ":reset", result=8, counts=(0, 2))

            # Adding/removing List and BigInt must not recompile main.
            plain = source.read_text()
            source.write_text(plain.replace(
                "    return ExitStatus(8)",
                "    val values: List[Int] = [8]\n    assert values[0] == 8\n    return ExitStatus(8)",
            ))
            build("generated, executable linked", result=8, counts=(1, 1))
            source.write_text(plain)
            build("generated, executable linked", result=8, counts=(1, 1))

            # Add several runtime features behind a chain of unchanged
            # callers. Only the leaf body needs new LLVM IR.
            chain = "".join(
                f"function step_{i}() -> ExitStatus:\n    return step_{i+1}()\n\n"
                for i in range(24)
            ) + """function step_24() -> ExitStatus:
    return ExitStatus(9)

@entry
function main() -> ExitStatus:
    return step_0()
"""
            source.write_text(chain)
            build("generated, executable linked", result=9, counts=(0, 26))
            for body in [
                'val values: List[Int] = [9]\n    assert values[0] == 9',
                'val word = "hello"\n    assert word.byte_length() == 5',
                'ignore files.read_text("absent.lsyn")',
                'val measure = 2.5\n    assert measure + measure == 5.0',
            ]:
                source.write_text(chain.replace("return ExitStatus(9)", body + "\n    return ExitStatus(9)"))
                build("generated, executable linked", result=9, counts=(25, 1))
            source.write_text(chain)
            build("generated, executable linked", result=9, counts=(25, 1))
            build("reused, executable unchanged", result=9, counts=(26, 0))

            # The list descriptor must be shared across object boundaries.
            sample = """function left() -> List[Int]:
    return [1, 2]

function right() -> List[Int]:
    return [3, 4]

function check_values(values: List[Int]):
    assert values[3] == 5, "last"

@entry
function main():
    check_values(left() + right())
"""
            source.write_text(sample)
            build("generated, executable linked", result=1, counts=(0, 4), diagnostic="example.lsyn:8:5")
            sample = "# shifted\n" + sample
            source.write_text(sample)
            build("generated, executable linked", result=1, counts=(4, 0), diagnostic="example.lsyn:9:5")
            # Change the number of sites in an earlier body.
            sample = sample.replace("return [1, 2]", "val first: Int = 1\n    return [first, first + 1]")
            source.write_text(sample)
            build("generated, executable linked", result=1, counts=(3, 1), diagnostic="example.lsyn:10:5")
            sample = sample.replace('"last"', '"tail"')
            source.write_text(sample)
            build("generated, executable linked", result=1, counts=(4, 0), diagnostic="assertion failed: tail")
            source.write_text(sample.replace("[3, 4]", "[3, 5]"))
            build("generated, executable linked", result=0, counts=(3, 1))

            # A change in the transitive worker graph adds cancellation
            # checks to square even though its own source did not change.
            tasks = """function square(value: Int[32]) -> Int[32]:
    return value * value

function plus(value: Int[32]) -> Int[32]:
    return value + 1

@entry
function main():
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => plus(2))
        val second = group.spawn(() => plus(3))
        (group.join(first), group.join(second))
    assert square(3) == 9
    assert a == 3 and b == 4
"""
            source.write_text(tasks)
            build("generated, executable linked", result=0, counts=(0, 3))
            tasks = tasks.replace("plus(2)", "square(2)").replace("a == 3", "a == 4")
            source.write_text(tasks)
            build("generated, executable linked", result=0, counts=(1, 2))
            source.write_text("# offset\n" + tasks)
            build("generated, executable linked", result=0, counts=(3, 0))
            # Moving the gap changes its offset without changing the types,
            # arity, spans or length check. Reuse only the caller.
            views = """function pick(xs: List[Int]) -> Int:
    return match xs:
        case [_, *rest]:
            rest[0]
        case _:
            0

@entry
function main() -> ExitStatus:
    if pick([7, 9]) == 9:
        return ExitStatus(9)
    return ExitStatus(7)
"""
            source.write_text(views)
            build("generated, executable linked", result=9, counts=(0, 2))
            source.write_text(views.replace("_, *rest", "*rest, _"))
            build("generated, executable linked", result=7, counts=(1, 1))
            build("executable unchanged", result=7, counts=(2, 0))
            slices = """function value(xs: Array[Int, 3]) -> Int:
    val selected = xs[1:]
    return selected[0]

@entry
function main() -> ExitStatus:
    if value(Array(1, 7, 9)) == 7:
        return ExitStatus(7)
    return ExitStatus(9)
"""
            source.write_text(slices)
            build("generated, executable linked", result=7, counts=(0, 2))
            source.write_text(slices.replace("xs[1:]", "xs[2:]"))
            build("generated, executable linked", result=9, counts=(1, 1))
            blocks = """function select(flag: Bool) -> ExitStatus:
    return if flag:
        do:
            val code = ExitStatus(7)
            code
    else:
        ExitStatus(9)

@entry
function main() -> ExitStatus:
    return select(true)
"""
            source.write_text(blocks)
            build("generated, executable linked", result=7, counts=(0, 2))
            source.write_text(blocks.replace("if flag:", "if not flag:"))
            build("generated, executable linked", result=9, counts=(1, 1))
            build("executable unchanged", result=9, counts=(2, 0))
            local = blocks.replace("do:", "do -> ExitStatus:").replace("            code", "            return code")
            source.write_text(local)
            build("generated, executable linked", result=7, counts=(1, 1))
            source.write_text(local.replace("ExitStatus(7)", "ExitStatus(6)"))
            build("generated, executable linked", result=6, counts=(1, 1))
            build("executable unchanged", result=6, counts=(2, 0))
            cow = """function seed() -> List[Int]:
    return [7]

@entry
function main() -> ExitStatus:
    var xs = seed()
    val saved = xs
    for i in range(0, 10000):
        xs.append(i)
    assert xs.length() == 10001
    if saved == [7]:
        return ExitStatus(7)
    return ExitStatus(9)
"""
            source.write_text(cow)
            build("generated, executable linked", result=7, counts=(0, 4))
            source.write_text(cow.replace("return [7]", "return [8]"))
            build("generated, executable linked", result=9, counts=(3, 1))
            build("executable unchanged", result=9, counts=(4, 0))
            # Reuse the seed and range helpers while switching the loop
            # from append to concatenation and an indexed write.
            updates = cow.replace("xs.append(i)", "xs += [i]\n        xs[i + 1] += 1").replace(
                "if saved == [7]:", "assert xs[10000] == 10000\n    if saved == [7]:")
            source.write_text(updates.replace("return [7]", "return [8]"))
            build("generated, executable linked", result=9, counts=(3, 1))
            source.write_text(updates)
            build("generated, executable linked", result=7, counts=(3, 1))
            build("executable unchanged", result=7, counts=(4, 0))
            # Rebuild source positions while reusing the machine code.
            # The replayed site must retain its Text coordinate hint.
            bounds = """function cut(s: Text) -> Text:
    return s[:s.byte_length()]

@entry
function main():
    ignore cut("привет")
"""
            source.write_text(bounds)
            build("generated, executable linked", result=1, counts=(0, 2), diagnostic="scalar_length()")
            source.write_text("\n" + bounds)
            build("generated, executable linked", result=1, counts=(2, 0), diagnostic="scalar_length()")
            # Changing just the measurement changes the contract even
            # though the fields, threshold and comparison stay identical.
            label = """struct Label:
    name: Text
    invariant name.scalar_length() <= 1

@entry
function main():
    ignore Label("猫")
"""
            source.write_text(label)
            build("generated, executable linked", result=0)
            source.write_text(label.replace("scalar_length", "byte_length"))
            build("generated, executable linked", result=1, diagnostic="E_INVARIANT")
            source.write_text(label)
            build("executable linked", result=0)
            size = """const LENGTH = WORD.scalar_length()
const WORD = "猫"

@entry
function main():
    assert LENGTH == 1
"""
            source.write_text(size)
            build("generated, executable linked", result=0)
            source.write_text(size.replace("猫", "猫猫"))
            build("generated, executable linked", result=1, diagnostic="E_ASSERT")
            # The root file stays unchanged while a private dependency of
            # the imported invariant bound changes and is then restored.
            limits = root / "limits.lsyn"
            limits.write_text("module limits\npublic const MAX = RAW\nconst RAW = 1\n")
            source.write_text("from limits import MAX\n" + label.replace("<= 1", "<= MAX").replace("猫", "猫猫"))
            build("executable linked", result=1, diagnostic="E_INVARIANT")
            limits.write_text("module limits\npublic const MAX = RAW\nconst RAW = 2\n")
            build("executable linked", result=0)
            limits.write_text("module limits\npublic const MAX = RAW\nconst RAW = 1\n")
            build("executable linked", result=1, diagnostic="E_INVARIANT")
            # Changing just a private function body must invalidate the
            # folded constant and all consumers of its public bound.
            bound = "module limits\npublic const MAX = limit()\nfunction limit() -> Int:\n    return "
            for value, result in [(2, 0), (1, 1), (2, 0)]:
                limits.write_text(bound + str(value) + "\n")
                build("executable linked", result=result, diagnostic="E_INVARIANT" if result else None)
            # Keep the callback type and binding fixed. Its lifted call must
            # use the current imported default on every incremental build.
            source.write_text("import limits\nval f: (Int) -> Int effects [] = limits.scale\nassert f(3) == 6\n")
            for factor, status in [(2, 0), (3, 1), (2, 0)]:
                limits.write_text(f"module limits\npublic function scale(x: Int, by: Int = {factor}) -> Int:\n    return x * by\n")
                build("executable linked", result=status, diagnostic="E_ASSERT" if status else None)
            # A lifted constructor must also consult imported field defaults.
            source.write_text("from limits import Pair\nfrom std.list import map\nassert map([3], Pair)[0].y == 4\n")
            for delta, status in [(1, 0), (2, 1), (1, 0)]:
                limits.write_text(f"module limits\npublic struct Pair:\n    x: Int\n    y: Int = x + {delta}\n")
                build("executable linked", result=status, diagnostic="E_ASSERT" if status else None)
            # The source of a generic function and its inferred result
            # type stay unchanged. Only a nested element changes.
            source.write_text("from limits import CONFIG\nassert CONFIG.items[1] == 2\n")
            config = """module limits
public struct Config:
    items: List[Int]
function id[T](x: T) -> T:
    return x
public const CONFIG = id(Config([1, 2]))
"""
            for value, result in [(2, 0), (3, 1), (2, 0)]:
                limits.write_text(config.replace("1, 2", f"1, {value}"))
                build("executable linked", result=result, diagnostic="E_ASSERT" if result else None)
            # Keep the consuming program, type and method signature fixed.
            # Change only a method body behind an interface constraint.
            source.write_text("from limits import MAX\nassert MAX == 42\n")
            method = """module limits
struct Size:
    value: Int
interface Measured:
    function count(self: Self) -> Int
extend Size:
    function count(self: Self) -> Int:
        return self.value * 2
function measure[T: Measured](x: T) -> Int:
    return x.count()
public const MAX = measure(Size(21))
"""
            for factor, result in [(2, 0), (3, 1), (2, 0)]:
                limits.write_text(method.replace("* 2", f"* {factor}"))
                build("executable linked", result=result, diagnostic="E_ASSERT" if result else None)
            # Both tag and payload participate in folding across modules.
            source.write_text("""from limits import CHOICE
const MAX = match CHOICE:
    case Some(n):
        n
    case None:
        0
assert MAX == 42
""")
            for value, result in [("Some(42)", 0), ("Some(43)", 1), ("Some(42)", 0), ("None", 1), ("Some(42)", 0)]:
                limits.write_text(f"module limits\npublic const CHOICE: Option[Int] = {value}\n")
                build("executable linked", result=result, diagnostic="E_ASSERT" if result else None)
        finally:
            process.communicate(":quit\n", timeout=10)
        if process.returncode:
            raise AssertionError("Build session failed")


if __name__ == "__main__":
    main()
