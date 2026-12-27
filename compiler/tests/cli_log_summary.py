"""Compare complete observations against the Python oracle on file and pipe inputs."""
import io
import os
import json
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
from log_reference import summarize
from log_corpus import corpus, record


def run(cmd, payload, expected):
    p = subprocess.run(cmd, input=payload, capture_output=True, timeout=40)
    actual = p.returncode, p.stdout, p.stderr
    if actual != expected:
        raise AssertionError((cmd, payload[:100], expected, actual))


cli, source = sys.argv[1:]
with tempfile.TemporaryDirectory() as work:
    binary = Path(work) / "summary"
    path = Path(work) / "records.jsonl"
    subprocess.run([cli, "build", source, binary], check=True, timeout=40)
    limited = Path(work) / "limited"
    subprocess.run([cli, "build", "--blob-bytes", "8192", source, limited], check=True, timeout=40)
    # A late error must preserve the record number and suppress the summary.
    prefix = (record("a" * 994) + b"\n") * 1024
    run([limited], prefix + b"x" * 8193, (2, b"", b"line 1025: too long\n"))
    commands = [[cli, mode, source] for mode in ("start", "start-jit")] + [[binary]]
    oracle = [sys.executable, Path(__file__).with_name("log_reference.py")]
    for cmd in [*commands, oracle]:
        usage = (64, b"", b"Usage: log_summary [FILE | --timeout-ms MS]\n")
        for args in (["a", "b"], ["--timeout-ms"], ["--timeout-ms", "-1"],
                     ["--timeout-ms", "4294967296"], ["--timeout-ms", "2s"]):
            run([*cmd, *args], b"", usage)
        row = record("ok") + b"\n"
        for value in ("4294967295", "+0004294967295"):
            run([*cmd, "--timeout-ms", value], row, summarize(io.BytesIO(row)))
        # input= writes after the process starts. A zero deadline needs data
        # and EOF queued before launch, including the signed spelling of zero.
        reader, writer = os.pipe()
        with os.fdopen(reader, "rb") as stream:
            with os.fdopen(writer, "wb") as sink:
                sink.write(row)
            result = subprocess.run([*cmd, "--timeout-ms", "-0"], stdin=stream, capture_output=True, timeout=8)
            if (result.returncode, result.stdout, result.stderr) != summarize(io.BytesIO(row)):
                raise AssertionError(result)
        for ms, fragment in [("0", b""), ("-0", b""), ("50", b'{"message":"\xf0\x9f'), ("50", b"x"*8+b"\r")]:
            # Preload before launch so that zero wait is deterministic.
            reader, writer = os.pipe()
            with os.fdopen(reader, "rb") as stream, os.fdopen(writer, "wb", buffering=0) as sink:
                sink.write(row + fragment)
                result = subprocess.run([*cmd, "--timeout-ms", ms], stdin=stream, capture_output=True, timeout=8)
                if (result.returncode, result.stdout, result.stderr) != (124, b"", b"line 2: stdin timed out\n"):
                    raise AssertionError(result)
    for cmd in commands:
        run([*cmd, path], b"", (1, b"", b"cannot read input\n"))
    for cmd in [[cli, mode, "--blob-bytes", "8192", source] for mode in ("start", "start-jit")] + [[limited]]:
        # Keep the pipe open. The extra byte alone must trigger the error,
        # without waiting for a delimiter, an EOF or a full 16 KiB block.
        child = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            child.stdin.write(record("ok") + b"\n" + b"x"*8193)
            child.stdin.flush()
            status = child.wait(timeout=8)
            out, err = child.communicate(timeout=3)
            if (status, out, err) != (2, b"", b"line 2: too long\n"):
                raise AssertionError((cmd, status, out, err))
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
    for i, payload in enumerate(corpus()):
        expected = summarize(io.BytesIO(payload))
        if i == 1 and expected != (0, b'{"debug":0,"info":0,"warn":0,"error":1}\n', b""):
            raise AssertionError(expected)
        path.write_bytes(payload)
        for cmd in commands:
            run(cmd, payload, expected)
            run([*cmd, path], b"", expected)
    print(f"{i+1} datasets x 2 sources x 3 modes + CLI and stalled-input checks")

    # The summary deliberately discards message text. Check the decoder's
    # actual values, including surrogate pairs and each escaped control.
    fixture = Path(__file__).parent / "fixtures" / "json_strings.lsyn"
    subprocess.run([cli, "build", fixture, binary], check=True, timeout=40)
    values = ["", "café", "🌳", "🧪/\\\"", "".join(map(chr, range(32))),
              "a"*200 + "\n" + "中"*100, "\U0010ffff", "\ud7ff", "\ue000"]
    for length in (127, 128, 129, 255, 256, 257):
        values.extend(["\n"*length, "a"*length + "\t" + "🌳"*length, "a\r"*length + "end"])
    payload = b"".join((json.dumps({"key": x}, ensure_ascii=ascii_only)+"\n").encode()
                       for ascii_only in (True, False) for x in values)
    collisions = {f"{i:02}abc": f"position {i}" for i in reversed(range(64))}
    payload += json.dumps(collisions).encode() + b"\n"
    payload += b'{"a":"1","\\u0061":"2"}\n{"x":"\\uDFFF"}\n'
    payload += record("", **{str(i): "x" for i in range(63)}) + b"\n"
    controls = [x for x in range(32) if x != 10]
    malformed = [b'{"x":"before' + bytes([x]) + b'after"}' for x in controls]
    # No closing quote on either the initial scan or the scan after an escape.
    malformed.extend([b'{"x":"unfinished', b'{"x":"first\\nsecond'])
    payload += b"".join(line + b"\n" for line in malformed)
    for cmd in [[cli, mode, fixture] for mode in ("start", "start-jit")] + [[binary]]:
        p = subprocess.run(cmd, input=payload, capture_output=True, timeout=40)
        rows = p.stdout.split(b"\n")
        if rows[-len(malformed)-1:-1] != [b"invalid"] * len(malformed):
            raise AssertionError(("malformed string", cmd, rows))
        rows = rows[:-len(malformed)-1] + [b""]
        if p.returncode or p.stderr or rows[-4:] != [b"duplicate", b"invalid", b"limit", b""]:
            raise AssertionError(p)
        if [json.loads(row) for row in rows[:-4]] != values * 2 + list(collisions.values()):
            raise AssertionError((cmd, rows))

    # The cumulative work limit may stop processing despite low RSS. Do not
    # emit a partial summary. One record fits, the second crosses the limit.
    limited = ["--list-work-bytes", "1536"]
    subprocess.run([cli, "build", *limited, source, binary], check=True, timeout=40)
    row = record("a" * 994) + b"\n"
    for cmd in [[cli, mode, *limited, source] for mode in ("start", "start-jit")] + [[binary]]:
        run(cmd, row, summarize(io.BytesIO(row)))
        p = subprocess.run(cmd, input=row*2, capture_output=True, timeout=40)
        if p.returncode != 1 or p.stdout or b"E_LIMIT" not in p.stderr or b"List work" not in p.stderr:
            raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))

    # Long runs of escapes must fit in small list budgets. Validate the
    # complete decoded value above and the summary's counters here.
    escaped = record("\n"*497) + b"\n"
    for cmd in [[cli, mode, *limited, source] for mode in ("start", "start-jit")] + [[binary]]:
        run(cmd, escaped, summarize(io.BytesIO(escaped)))

    # Keep safety checks tied to a real application, including diagnostic codes.
    source_text = Path(source).read_text()
    modified = Path(work) / "log_summary.lsyn"
    for old, new, code in [
        ("consume(inout counts,", "consume(counts,", b"E_ACCESS"),
        ("stdout.write_line(summary)?", "stdout.write_line(summary)", b"E_MUST_USE"),
        ('        case Err(_):\n            stderr.write_line("cannot read input")?\n            return Ok(1)', "", b"E_MATCH"),
        ("json.decode_string_object(line).ok()?", "json.decode_string_object(line)?", b"E_PROPAGATE"),
        ("start = 1", 'start = "1"', b"E_TYPE"),
        ("    val fields = json.decode_string_object", "    effects []\n    ignore stdout.write(line)\n    val fields = json.decode_string_object", b"E_EFFECT"),
    ]:
        if old not in source_text:
            raise AssertionError(f"outdated negative example: {old}")
        modified.write_text(source_text.replace(old, new, 1))
        p = subprocess.run([cli, "check", modified], capture_output=True, timeout=15)
        if p.returncode != 1 or code not in p.stderr:
            raise AssertionError((old, code, p.stderr))
