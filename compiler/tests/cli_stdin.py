"""Standard input through pipes, redirection and isolated entrypoints."""
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile


def commands(source, *options):
    binary = root / source.stem
    subprocess.run([cli, "build", *options, source, binary], check=True, timeout=30)
    return [[cli, mode, *options, source] for mode in ("start", "start-jit")] + [[binary]]


def run(cmd, data, expected, status=0, error=b""):
    result = subprocess.run(cmd, input=data, capture_output=True, timeout=15)
    if (result.returncode != status or result.stdout != expected or
            (error not in result.stderr if error else bool(result.stderr))):
        raise AssertionError((cmd, result.returncode, result.stdout[:200], result.stderr[:300]))


def interactive(command):
    # A short read must reach the consumer before either EOF or a full chunk.
    # Split an emoji across two writes and force the first prefix to be read.
    p = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, bufsize=0)
    try:
        for sent, expected in [(b"abc\xf0\x9f", b"abc"), (b"\x8c\xb3", "🌳".encode())]:
            p.stdin.write(sent)
            received = b""
            while len(received) < len(expected):
                if not select.select([p.stdout], [], [], 5)[0]:
                    raise AssertionError(f"reader waited for EOF: {command}")
                part = os.read(p.stdout.fileno(), 32)
                if not part:
                    raise AssertionError(f"early EOF: {command}")
                received += part
            if received != expected:
                raise AssertionError((received, expected))
        out, err = p.communicate(timeout=5)
        if p.returncode or out or err:
            raise AssertionError((command, p.returncode, out, err))
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()


cli, examples = sys.argv[1], Path(sys.argv[2])
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    wc = examples / "wc.lang"
    counters = commands(wc)
    data = bytes(range(256)) * 8192 + b"\x00\n\xff"
    counts = f"{data.count(bytes([10]))} {len(data)}\n".encode()
    file = root / "input.bin"
    file.write_bytes(data)
    for command in counters:
        run(command, b"", b"0 0\n")
        run([*command, "-"], data, counts)
        with file.open("rb") as stream:
            result = subprocess.run(command, stdin=stream, capture_output=True, timeout=10)
        if result.returncode or result.stdout != counts or result.stderr:
            raise AssertionError(result)
        run(["sh", "-c", 'exec 0<&-; exec "$@"', "closed", *command], b"", b"", 1, b"FileError.Unavailable")

    copier = examples / "byte_filter.lang"
    large = b"x" * (16 * 1024**2 + 1)
    for command in commands(copier):
        for payload in (b"", data, large):
            result = subprocess.run(command, input=payload, capture_output=True, timeout=15)
            if result.returncode or result.stdout != payload or result.stderr != f"{len(payload)} bytes\n".encode():
                raise AssertionError((command, result.returncode, len(result.stdout), result.stderr[:100]))
        run(["sh", "-c", 'exec 2>&-; exec "$@"', "closed", *command], b"abc", b"abc", 1)
    for command in commands(copier, "--output-bytes", "11"):
        run(command, b"abc", b"abc", 0, b"3 bytes\n")
        run(command, b"abcd", b"abcd", 1, b"E_LIMIT")

    raw = root / "raw.lang"
    raw.write_text("""@entry
function main() -> Result[ExitStatus, ConsoleError]:
    stdout.write(text = "out")?
    stderr.write("err")?
    for part in stdin.chunks(64):
        match part:
            case Ok(data):
                stderr.write_bytes(data = data)?
                console.write_bytes(data)?
            case Err(_):
                return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
""")
    for command in commands(raw):
        payload = b"\x00\xff\n\x80"
        result = subprocess.run(command, input=payload, capture_output=True, timeout=15)
        if result.returncode or result.stdout != b"out"+payload or result.stderr != b"err"+payload:
            raise AssertionError(result)
    for call, code in [('stderr.write_bytes("text")', b"E_TYPE"),
                       ('stdout.write("text".encode_utf8())', b"E_TYPE"),
                       ('stderr.write("no")', b"E_EFFECT")]:
        raw.write_text(f'function test() -> Int:\n    effects []\n    ignore {call}\n    return 0\n')
        result = subprocess.run([cli, "check", raw], capture_output=True, timeout=10)
        if not result.returncode or code not in result.stderr:
            raise AssertionError(result)

    large_text = root / "large_text.lang"
    large_text.write_text((examples / "utf8_filter.lang").read_text().replace("stdin.text_chunks()", "stdin.text_chunks(4194304)"))
    for command in commands(large_text):
        interactive(command)
        run(command, b"abc\xf0\x9f", b"abc", 2, b"Invalid UTF-8 at byte 3\n")

    filters = commands(examples / "utf8_filter.lang")
    valid = ("a\x00é漢🌳\n" * 100000).encode()
    for command in filters:
        interactive(command)
        run(command, valid, valid)
        run(command, b"abc\xed\xa0\x80", b"abc", 2, b"Invalid UTF-8 at byte 3\n")
        run(command, b"abc\xf0\x9f", b"abc", 2, b"Invalid UTF-8 at byte 3\n")

    # Real binary producer/consumer pipeline, with no shell or temporary file.
    producer = subprocess.Popen(filters[-1], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    consumer = subprocess.Popen(counters[-1], stdin=producer.stdout, stdout=subprocess.PIPE)
    producer.stdout.close()
    try:
        producer.stdin.write(valid)
        producer.stdin.close()
        out, _ = consumer.communicate(timeout=15)
        if producer.wait(timeout=5) or consumer.returncode or out != f"100000 {len(valid)}\n".encode():
            raise AssertionError((producer.returncode, consumer.returncode, out))
    finally:
        for proc in (producer, consumer):
            if proc.poll() is None:
                proc.kill()
                proc.wait()

    scope = Path(__file__).parent / "fixtures" / "stdin_scope.lang"
    defaults = scope.with_name("chunk_defaults.lang")
    boundary = root / "boundary.txt"
    for cap in (257, 65536):
        options = ["--blob-bytes", str(cap)] if cap < 65536 else []
        programs = commands(defaults, *options)
        bundle = root / f"chunks-{cap}"
        if sys.platform in ("darwin", "linux"):
            subprocess.run([cli, "build-bundle", *options, bundle, f"app={defaults}"], check=True, timeout=30)
            programs.append([bundle / "run", "app"])
        for split in (1, 2, 3):
            data_at_boundary = b"a"*(cap-split) + "🌳".encode() + b"tail"
            boundary.write_bytes(data_at_boundary)
            for cmd in programs:
                run([*cmd, boundary], b"", str(cap).encode() + b"\n" + data_at_boundary)
                run(cmd, data_at_boundary, data_at_boundary)
        for cmd in programs:
            interactive(cmd)
            run([*cmd, "ordered", "test"], b"abc\x00def", b"abc\x00def")

    # A cached reader must take the new target from its invocation context.
    rebuilt = root / "rebuilt"
    subprocess.run([cli, "build", "--session", defaults, rebuilt], input=b":limits blob-bytes 257\n:quit\n",
                   capture_output=True, check=True, timeout=30)
    run([rebuilt, boundary], b"", b"257\n" + data_at_boundary)
    for command in commands(scope, "--file-io-bytes", "5"):
        run(command, "a🌳".encode(), b"")
    # A text error leaves the offending scalar and all subsequent bytes
    # for the next byte reader. Exercise both the OS and lines() read-ahead.
    recover = scope.with_name("stdin_recover.lang")
    for command in commands(recover, "--file-io-bytes", "32"):
        for mode in ("text", "line", "early"):
            header = b"header\n" if mode == "line" else b""
            for start in (0, 1, 4, 6, 7, 8, 15):
                for invalid in (b"\xff", b"\xf0\x9fX", b"\xed\xa0\x80"):
                    damaged = (b"a"*start + invalid + b"\x00tail").ljust(32-len(header), b"z")
                    error = b"" if mode == "early" and start else f"invalid at {start}\n".encode()
                    run([*command, mode], header + damaged, damaged, error=error)
            for cut in (1, 2, 3):
                damaged = b"abc" + "🌳".encode()[:cut]
                run([*command, mode], header + damaged, damaged,
                    error=b"" if mode == "early" else b"invalid at 3\n")

    small = scope.with_name("stdin_small_scalar.lang")
    auto_small = root / "auto_small.lang"
    auto_small.write_text(small.read_text().replace("chunks(3)", "chunks()"))
    for command in commands(small, "--blob-bytes", "3", "--file-io-bytes", "6") + commands(
            auto_small, "--blob-bytes", "3", "--file-io-bytes", "6"):
        for prefix in ("", "a", "ab"):
            payload = (prefix + "🌳").encode().ljust(6, b"Z")
            run(command, payload, payload)

    for command in commands(wc, "--file-io-bytes", "3"):
        run(command, b"abc", b"0 3\n")
        run(command, b"abcd", b"", 1, b"E_LIMIT")
    for mode in ("run", "jit"):
        result = subprocess.run([cli, mode, wc, "counts_stdin"], input=b"abc", capture_output=True, timeout=10)
        if result.returncode or result.stderr or b"FileError.Unavailable" not in result.stdout:
            raise AssertionError(result)

    # A program using only stderr must still select the console ABI.
    raw.write_text("""@entry
function main() -> Result[ExitStatus, ConsoleError]:
    stderr.write_line("only")?
    return Ok(ExitStatus(0))
""")
    for command in commands(raw, "--output-bytes", "4"):
        result = subprocess.run(command, input=b"", capture_output=True, timeout=15)
        if result.returncode != 1 or result.stdout or not result.stderr.startswith(b"error[E_LIMIT]"):
            raise AssertionError(result)
    for mode in ("run", "jit"):
        result = subprocess.run([cli, mode, raw, "main"], input=b"", capture_output=True, timeout=15)
        if result.returncode or result.stderr or b"ConsoleError.Unavailable" not in result.stdout:
            raise AssertionError(result)

    def stalled(command, payload, resume=None):
        # Preload the input before launching. Keep the writer open so that an
        # empty pipe cannot be mistaken for EOF, even with timeout_ms = 0.
        reader, writer = os.pipe()
        with os.fdopen(reader, "rb") as source, os.fdopen(writer, "wb", buffering=0) as sink:
            if sink.write(payload) != len(payload):
                raise AssertionError("short test write")
            proc = subprocess.Popen(command, stdin=source, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            try:
                if resume is not None:
                    if not select.select([proc.stderr], [], [], 5)[0] or proc.stderr.readline() != b"retry\n":
                        raise AssertionError(f"timeout did not reach the handler: {command}")
                    sink.write(resume)
                    sink.close()
                out, err = proc.communicate(timeout=6)
                expected = ((124, payload, b"Timed out waiting for stdin\n") if resume is None else
                            (0, payload + resume, b""))
                if (proc.returncode, out, err) != expected:
                    raise AssertionError((command, proc.returncode, out, err))
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()

    timed = examples / "timed_filter.lang"
    for command in commands(timed):
        run(command, b"", b"")
        run(command, b"\xff\0data", b"\xff\0data")
        stalled(command, b"data")
    immediate = root / "immediate.lang"
    immediate.write_text(timed.read_text().replace("timeout_ms = 1000", "timeout_ms = 0"))
    for command in commands(immediate):
        stalled(command, b"")
        stalled(command, b"\x00\xff")
        # Zero wait is a readiness probe. Both data and EOF must be
        # observable before the reader starts, even for a fast AOT binary.
        reader, writer = os.pipe()
        with os.fdopen(reader, "rb") as ready:
            with os.fdopen(writer, "wb") as sink:
                sink.write(b"x")
            result = subprocess.run(command, stdin=ready, capture_output=True, timeout=10)
        if (result.returncode, result.stdout, result.stderr) != (0, b"x", b""):
            raise AssertionError((command, result))
        with file.open("rb") as stream:
            result = subprocess.run(command, stdin=stream, capture_output=True, timeout=10)
        if result.returncode or result.stdout != data or result.stderr:
            raise AssertionError((command, result.returncode, result.stderr))
    for command in commands(scope.with_name("stdin_dynamic_timeout.lang")):
        interactive(command)
    for option in ("Some(0)", "None"):
        immediate.write_text(timed.read_text().replace("timeout_ms = 1000", f"timeout_ms = {option}"))
        for command in commands(immediate):
            if option == "Some(0)":
                stalled(command, b"abc")
            else:
                run(command, b"abc", b"abc")
    immediate.write_text(scope.with_name("stdin_resume.lang").read_text()
        .replace("timeout_ms = 100", "timeout_ms = Some(100)").replace("timeout_ms = 3000", "timeout_ms = None"))
    for command in commands(immediate, "--file-io-bytes", "5"):
        stalled(command, b"a" + "🌳".encode()[:2], "🌳".encode()[2:])
    for command in commands(scope.with_name("stdin_resume.lang"), "--file-io-bytes", "5"):
        for split in (1, 2, 3):
            scalar = "🌳".encode()
            stalled(command, b"a" + scalar[:split], scalar[split:])
    for arg, code in [('65536, 1000', b'E_ARGUMENT'), ('timeout = 1', b'E_ARGUMENT'),
                      ('timeout_ms = Some(true)', b'E_TYPE'), ('timeout_ms = "bad"', b'E_TYPE')]:
        immediate.write_text(timed.read_text().replace("timeout_ms = 1000", arg))
        result = subprocess.run([cli, "check", immediate], capture_output=True, timeout=10)
        if not result.returncode or code not in result.stderr:
            raise AssertionError(result)
