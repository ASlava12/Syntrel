"""Check single and repeated RV64 jobs, private stacks and tagged results."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = sys.argv[1]
src = Path(__file__).resolve().parents[2] / "examples/kernel/riscv64"
tools = ("llvm-mc", "llvm-nm", "ld.lld", "qemu-system-riscv64")
missing = [tool for tool in tools if not shutil.which(tool)]
if missing:
    print("Missing tools:", ", ".join(missing))
    sys.exit(77)


def run(*cmd):
    return subprocess.check_output(cmd, timeout=15)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    image = root / "parallel.elf"
    objects = []
    for fn in ("partial", "report", "next_job"):
        obj = root / (fn + ".o")
        if fn != "next_job":
            objects.append(obj)
        module = "batch.lsyn" if fn == "next_job" else "parallel.lsyn"
        report = run(cli, "emit-object", src / module, fn, obj, "riscv64-virt",
                     "--stack-guard", "--export", fn, "--report")
        assert b"runtime" not in report and b"undefined" not in report, report
        fields = dict(line.split(b"\t") for line in report.splitlines())
        assert 0 < int(fields[b"stack_frame_bytes"]) < 16384 - 64

    source = (src / "parallel.S").read_text()

    def build(workers, count, text=source, batch=False):
        start = root / "start.o"
        if batch:
            text = ".equ BATCH, 1\n" + text
        extra = [root / "next_job.o"] if batch else []
        subprocess.run(["llvm-mc", "-triple=riscv64-unknown-none-elf", "-mattr=+m,+a,+c,+zicsr,+zifencei",
                        f"--defsym=HARTS={workers}", f"--defsym=ITEMS={count}",
                        "-filetype=obj", "-o", start], input=text.encode(), check=True, timeout=10)
        run("ld.lld", "-m", "elf64lriscv", "--no-relax", "--no-undefined", "-static",
            "-T", src / "virt.ld", start, *objects, *extra, "-o", image)
        assert not run("llvm-nm", "-u", image)
        s = {name: int(address, 16) for address, _, name in
             (line.split() for line in run("llvm-nm", "--defined-only", image).decode().splitlines())}
        assert s["initialized"] + 8 <= s["bss_start"] <= s["arrived"]
        assert s["done"] + workers * 8 <= s["report_args"] == s["results"] - 24
        assert s["results"] + 192 == s["numbered"] < s["worker_stacks"] and s["worker_stacks"] % 16 == 0
        assert s["worker_stacks_end"] - s["worker_stacks"] == workers * 16384
        assert s["worker_stacks_end"] <= s["bss_end"]

    def boot(harts, status=0, expected=b""):
        p = subprocess.run(["qemu-system-riscv64", "-machine", "virt", "-smp", str(harts),
                            "-m", "128M", "-bios", "none", "-display", "none", "-monitor", "none",
                            "-serial", "stdio", "-nic", "none", "-kernel", image],
                           capture_output=True, timeout=15)
        assert (p.returncode, p.stdout) == (status, expected), p

    def line(workers, count, job=None):
        low = 1
        sums = []
        for left in range(workers, 0, -1):
            high = low + (count + 1 - low + left - 1) // left
            sums.append(sum(range(low, high)))
            low = high
        assert sum(sums) == count * (count + 1) // 2
        fields = [*sums, sum(sums)]
        if job is not None:
            fields.insert(0, job)
        return (" ".join(f"{n:016x}" for n in fields) + "\n").encode()

    for workers, count in [(n, 100003) for n in range(1, 9)] + [(4, 0), (8, 3), (1, 1000000)]:
        build(workers, count)
        expected = line(workers, count)
        boot(workers, expected=expected)
        if workers == 3:
            boot(4, expected=expected)  # one unconfigured hart stays parked
        if workers == 8:
            boot(8, expected=expected)

    # Only one secondary gets an invalid floor. No partial report can escape.
    build(4, 99, source.replace("    call syntrel_entry_stack_as_partial", """
    li t0, 2
    bne s0, t0, 1f
    mv a7, sp
1:  call syntrel_entry_stack_as_partial"""))
    boot(4, 6)
    call = "    call syntrel_entry_stack_as_partial"
    build(4, 99, source.replace(call, call + "\n    sd zero, 0(s2)"))
    boot(4, 1)
    build(2, 99)
    boot(1, 3)
    # Stop one worker after the barrier and shorten only the join timeout.
    stalled = source.replace("    sd s4, 0(s7)", "    bnez s0, park\n    sd s4, 0(s7)", 1)
    build(2, 99, stalled.replace("li t4, 100000000", "li t4, 1000000"))
    boot(2, 5)
    # Check that a corrupted partial is rejected before the first UART byte.
    build(4, 99, source.replace("    la a0, report_args", "    la t0, results\n    sd zero, 40(t0)\n    la a0, report_args"))
    boot(4, 1)

    counts = [100003, 0, 3, 3, 4097, 100003]

    def rows(workers, jobs=len(counts)):
        return b"".join(line(workers, n, job) for job, n in enumerate(counts[:jobs], 1))

    for workers in range(1, 9):
        build(workers, 0, batch=True)
        boot(workers, expected=rows(workers))

    # Count actual entries in an independent per-hart register, including
    # zero-length jobs and repeated identical work.
    counted = source.replace("    li s4, 0", "    li s8, 0\n    li s4, 0").replace(
        "    call syntrel_entry_stack_as_partial", """    addi s8, s8, 1
    bne s8, s4, corrupt
    call syntrel_entry_stack_as_partial""")
    build(8, 0, counted, batch=True)
    boot(8, expected=rows(8))

    # Job 4 has exactly the same partials as job 3. Stale tags and wrong
    # worker IDs must still fail before any bytes of the fourth report.
    for offset, tag in [(24, 3), (32, 0)]:
        corrupt = source.replace("    la a0, report_args", f"""    li t0, 4
    bne s4, t0, 1f
    la t0, results
    li t1, {tag}
    sd t1, {offset}(t0)
1:  la a0, report_args""")
        build(4, 0, corrupt, batch=True)
        boot(4, 1, rows(4, 3))

    # A previous completion is not sufficient, even when the value matches.
    stale = source.replace("    sd s4, 0(s7)", """    li t0, 4
    bne s4, t0, 1f
    bnez s0, park
1:  sd s4, 0(s7)""").replace("li t4, 100000000", "li t4, 5000000")
    build(2, 0, stale, batch=True)
    boot(2, 5, rows(2, 3))

    # A future completion, a repeated or skipped publication, or an invalid
    # job size must not permit execution of the next job.
    future = source.replace("    sd s4, 0(s7)", """    addi t0, s4, 1
    sd t0, 0(s7)""")
    build(2, 0, future, batch=True)
    boot(2, 7)
    def job_source(body):
        path = root / "jobs.lsyn"
        path.write_text("function next_job(completed: UInt[64]) -> (UInt[64], UInt[64]):\n"
                        "    effects []\n" + body)
        run(cli, "emit-object", path, "next_job", root / "next_job.o", "riscv64-virt",
            "--stack-guard", "--export", "next_job")

    for job, count in [(1, 0), (3, 0), (2, 1000001)]:
        job_source(f"""    if completed == 0:
        return (1, 100003)
    return ({job}, {count})
""")
        build(2, 0, batch=True)
        boot(2, 7, rows(2, 1))

    # No work and a long stream computed at runtime, crossing the byte boundary.
    job_source("    return (0, 0)\n")
    build(2, 0, batch=True)
    boot(2)
    job_source("""    if completed >= 257:
        return (0, 0)
    return (completed + 1, completed % 13)
""")
    build(8, 0, counted, batch=True)
    boot(8, expected=b"".join(line(8, n % 13, n + 1) for n in range(257)))
