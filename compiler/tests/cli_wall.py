"""Hard execution deadline across blocking I/O, capture and pipeline stages."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile
import time

cli, examples, capture = sys.argv[1:]
examples = Path(examples)


def commands(source, ms):
    binary = root / source.stem
    options = ["--wall-ms", str(ms)]
    subprocess.run([cli, "build", *options, source, binary], timeout=30, check=True)
    result = [[cli, mode, *options, source] for mode in ("start", "start-jit")] + [[binary]]
    if sys.platform in ("darwin", "linux"):
        # The watchdog must reap children from the loaded profile's own registry.
        bundle = root / (source.stem + "-bundle")
        subprocess.run([cli, "build-bundle", *options, bundle, f"app={source}"], timeout=30, check=True)
        result.append([bundle / "run", "app"])
    return result


def gone(marker):
    pid = int(marker.read_text())
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return
    raise AssertionError(f"unreaped child {pid}")


def timed(cmd, ms, **kwargs):
    before = time.monotonic()
    p = subprocess.run(cmd, timeout=8, **kwargs)
    elapsed = time.monotonic() - before
    if p.returncode != 124 or elapsed < ms / 1000 * .85 or p.stderr:
        raise AssertionError((cmd, p, elapsed))
    return p


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    copy = examples / "byte_filter.lang"
    for cmd in commands(copy, 250):
        p = subprocess.run(cmd, input=b"a\0b", capture_output=True, timeout=8)
        assert (p.returncode, p.stdout, p.stderr) == (0, b"a\0b", b"3 bytes\n"), p
        r, w = os.pipe()
        with os.fdopen(r, "rb") as reader, os.fdopen(w, "wb", buffering=0) as writer:
            writer.write(b"sent")
            p = timed(cmd, 250, stdin=reader, capture_output=True)
            assert p.stdout == b"sent"
        # Stuck with both output descriptors full. No diagnostic may block exit.
        r, w = os.pipe()
        with os.fdopen(r, "rb") as reader, os.fdopen(w, "wb") as writer:
            os.set_blocking(w, False)
            try:
                while True:
                    os.write(w, b"z"*512)
            except BlockingIOError:
                pass
            os.set_blocking(w, True)
            timed(cmd, 250, input=b"x", stdout=writer, stderr=writer)
    if capture == "1":
        # Both independent process groups must be stopped before status 124.
        pipeline = root / "groups.lang"
        pipeline.write_text("""@entry
function main(args: List[Text]) -> Result[ExitStatus, ProcessPipelineError]:
    val first = ["/bin/sh", "-c", args[0], "first", args[1]]
    val second = ["/bin/sh", "-c", args[0], "second", args[2]]
    val output = process.pipeline([first, second])?
    return Ok(ExitStatus(0))
""")
        script = 'echo $$ > "$1"; exec /bin/sleep 15'
        for cmd in commands(pipeline, 600):
            first, second = root / "one", root / "two"
            timed([*cmd, script, first, second], 600, capture_output=True)
            for marker in (first, second):
                gone(marker)
                marker.unlink()
        for cmd in commands(examples / "capture_log.lang", 500):
            marker = root / "leader"
            timed([*cmd, root / "out", root / "err", "/bin/sh", "-c", script, "capture", marker],
                  500, capture_output=True)
            gone(marker)
            marker.unlink()
            assert not (root / "out").exists() and not (root / "err").exists()
    # Keep the step budget high enough to distinguish a hard deadline from
    # a MIR budget failure, even in a pure native computation.
    spin = root / "spin.lang"
    spin.write_text("""@entry
function main() -> ExitStatus:
    var i: UInt[64] = 0
    var value: UInt[64] = 5
    while i < 1000000000000:
        value = (value * value + 1) % 1000003
        i += 1
    if value == 0:
        return ExitStatus(1)
    return ExitStatus(0)
""")
    opts = ["--wall-ms", "120", "--steps", "100000000000000"]
    for mode in ("start", "start-jit"):
        timed([cli, mode, *opts, spin], 120, capture_output=True)
    for session in ([], ["--session"]):
        binary = root / "spin"
        result = subprocess.run([cli, "build", *session, *opts, spin, binary],
                                input=b"\n:quit\n", capture_output=True, timeout=30, check=True)
        if session:
            assert b"executable unchanged" in result.stdout, result
        timed([binary], 120, capture_output=True)
    # Changing the launcher policy must relink only the wrapper.
    result = subprocess.run([cli, "build", "--session", "--steps", opts[-1], spin, binary],
                            input=b":wall-ms 250\n:wall-ms off\n:wall-ms 120\n:quit\n",
                            capture_output=True, timeout=30, check=True)
    assert result.stdout.count(b"executable linked") == 4, result
    assert result.stdout.count(b"functions: 1 reused, 0 generated") == 3, result
    timed([binary], 120, capture_output=True)
    for options in [["start", "--wall-ms", "0"], ["build", "--wall-ms", "4294967296"],
                    ["start-jit", "--wall-ms", "1", "--wall-ms", "2"], ["run", "--wall-ms", "1"]]:
        p = subprocess.run([cli, *options, copy], capture_output=True, timeout=8)
        assert p.returncode and b"E_ARGUMENT" in p.stderr, p
