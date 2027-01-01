"""Reproduce the same property failure after deleting Bytes input chunks."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
edge = Path(__file__).resolve().parents[2] / "examples/edge/http/http2"


def run(*args, status=0):
    p = subprocess.run([cli, *args], cwd=root, text=True, capture_output=True, timeout=20)
    assert p.returncode == status, p
    if args[0] == "shrink" and status:
        assert not p.stdout, p
    return p


def shrink(prop, data, *options, status=0):
    return run("shrink", *options, "property.lsyn", prop, data, status=status)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    scratch = root / "temporary builds"
    scratch.mkdir()
    os.environ["TMPDIR"] = str(scratch)
    shutil.copy(edge / "frame.lsyn", root)
    source = root / "property.lsyn"
    source.write_text("""module property
import frame

public function exact(borrow raw: Bytes):
    match frame.scan(raw):
        case Ok(Some((value, end))):
            assert end == raw.byte_length()
        case Ok(None):
            pass
        case Err(_):
            pass

function reject(borrow raw: Bytes):
    assert raw.byte_length() == 1

public function same(borrow raw: Bytes):
    if raw.byte_length() < 3:
        reject(raw)
    else:
        reject(raw)

public function marker(raw: Bytes):
    if raw.byte_length() == 0:
        assert raw.byte_length() == 1
    else:
        assert raw[0] != 255 or raw[raw.byte_length() - 1] != 0

public function empty(raw: Bytes):
    assert raw.byte_length() > 99

public function io(raw: Bytes):
    val ignored = stdout.write_bytes(raw).ok()

public function result(raw: Bytes) -> UInt[64]:
    return raw.byte_length()

public function contract(raw: Bytes):
    requires raw.byte_length() <= 2
    assert raw.byte_length() == 2

public function index(raw: Bytes):
    assert raw[2] == 7

public function mixed(raw: Bytes):
    val step = raw.byte_length()
    val data = raw[::step]
    assert data.byte_length() > 5

public function complete(raw: Bytes):
    if raw.byte_length() >= 9:
        assert frame.scan(raw) != Ok(None)
""")
    # Same assertion and diagnostic, reached through two different call sites.
    case = shrink("same", "hex:000102030405")
    assert "6 -> 3 bytes" in case.stderr and r'b"\x03\x04\x05"' in case.stdout
    assert "4 -> 2 bytes" in shrink("marker", "hex:ff010200").stderr
    assert r'b"\xff\x00"' in shrink("marker", r'b"\xffAB\x00"').stdout
    assert 'subject.empty(b"")' in shrink("empty", "hex:0001").stdout
    assert "E_PRECONDITION: 4 -> 3 bytes" in shrink("contract", "hex:00010203").stderr
    assert "E_INDEX: 2 -> 0 bytes" in shrink("index", "hex:0001").stderr

    for prop in ("reject", "io", "result"):
        assert "public effect-free" in shrink(prop, "hex:ffff", status=1).stderr
    assert "passed" in shrink("exact", "hex:000000000000000000", status=1).stderr
    assert "E_ARGUMENT" in shrink("same", "hex:0", status=1).stderr
    assert "E_LIMIT" in shrink("same", "hex:00", "--steps", "1", status=1).stderr
    limited = shrink("same", "hex:000102030405", "--attempts", "1")
    assert "attempt limit reached" in limited.stderr and "6 -> 6 bytes" in limited.stderr

    # A deliberately incorrect assumption: scan must consume the entire buffer.
    seed = "hex:000000000000000000ffff11121212"
    reduced = shrink("exact", seed)
    assert "E_ASSERT: 15 -> 10 bytes" in reduced.stderr
    assert reduced.stdout == shrink("exact", seed).stdout
    data = bytes.fromhex("".join(re.findall(r"\\x([0-9a-f]{2})", reduced.stdout)))
    assert len(data) == 10 and data[:3] == bytes(3)
    assert shrink("exact", "hex:" + data.hex()).stdout == reduced.stdout
    for i in range(len(data)):
        run("run", "property.lsyn", "exact", "hex:" + (data[:i] + data[i+1:]).hex())
    (root / "replay_test.lsyn").write_text(reduced.stdout)
    for mode in ("--both", "--aot"):
        failed = run("test", mode, "replay_test.lsyn", status=1)
        assert "E_ASSERT" in failed.stderr and "property.lsyn:7:" in failed.stderr, failed
    # Auto-discovery identifies an exact seed. Replaying the selector and
    # passing its raw bytes explicitly must give the same regression source.
    def generated(prop, *selector, kind="frame.Wire", status=0):
        return run("shrink", "--samples", kind, "property.lsyn", prop, *selector, status=status)

    auto = generated("exact")
    assert "sample frame.Wire payload_empty:tail" in auto.stderr
    assert auto.stdout == generated("exact", "payload_empty:tail").stdout
    assert auto.stdout == shrink("exact", "hex:" + "00"*9 + "21").stdout
    assert "passed" in generated("exact", "payload_empty", status=1).stderr
    assert "passed" in generated("complete", "frame_one", kind="frame.Header", status=1).stderr
    assert "passed" in generated("complete", "payload_256", status=1).stderr
    assert "unknown sample" in generated("exact", "unknown", status=1).stderr
    assert "BinaryHeader" in generated("exact", kind="frame.Frame", status=1).stderr
    for invalid in ("payload_one:cut=10", "payload_one:cut=-1", "payload_one:other"):
        assert "name:cut=N" in generated("exact", invalid, status=1).stderr

    short = generated("complete", "payload_256:cut=264")
    assert "264 -> 9 bytes" in short.stderr
    assert short.stdout == shrink("complete", "hex:000100" + "a5"*6 + bytes(range(255)).hex()).stdout
    assert r'b"\x00\x01\x00\xa5\xa5\xa5\xa5\xa5\xa5"' in short.stdout
    # Edge rejects the declared maximum at its own read limit before waiting for a body.
    assert "passed" in generated("complete", "payload_declared_max", status=1).stderr
    assert "payload_one:cut=9" in generated("complete").stderr
    # Reuse a single native property for many attempts. Both modes retain
    # their own diagnostic location and the reference interpreter outcome.
    # Removing everything changes the assertion into a zero slice step.
    # Reject that candidate, then keep reducing to the one-byte assertion.
    for flags in ((), ("--jit",), ("--aot",)):
        mixed = shrink("mixed", "hex:010203", *flags)
        assert "E_ASSERT: 3 -> 1 bytes" in mixed.stderr, mixed
        assert "E_SLICE: 0 -> 0 bytes" in shrink("mixed", "hex:", *flags).stderr
    for backend in ("--jit", "--aot"):
        label = backend[2:].upper()
        native = run("shrink", backend, "--samples", "frame.Wire", "property.lsyn",
                     "complete", "payload_256:cut=264")
        assert native.stdout == short.stdout and f"{label}, interpreter: E_ASSERT" in native.stderr
        assert "264 -> 9 bytes" in native.stderr, native
        assert shrink("same", "hex:000102030405", backend).stdout == case.stdout
        assert "E_PRECONDITION: 4 -> 3 bytes" in shrink("contract", "hex:00010203", backend).stderr
        assert "E_INDEX: 2 -> 0 bytes" in shrink("index", "hex:0001", backend).stderr
        assert "passed" in shrink("same", "hex:00", backend, status=1).stderr
        assert "E_LIMIT" in shrink("same", "hex:0001", backend, "--steps", "1", status=1).stderr
        assert "public effect-free" in shrink("io", "hex:00", backend, status=1).stderr
        assert not list(scratch.glob(".syntrel-link*"))
    assert "at most one" in shrink("same", "hex:0001", "--jit", "--aot", status=1).stderr
    (root / "generated_test.lsyn").write_text(short.stdout)
    for mode in ("--both", "--aot"):
        failed = run("test", mode, "generated_test.lsyn", status=1)
        assert "E_ASSERT" in failed.stderr and "regression_complete" in failed.stderr

    # Resolve qualified and direct imports in the property's source scope.
    original = source.read_text()
    source.write_text(original.replace("import frame", "import frame as h2").replace("frame.scan", "h2.scan"))
    assert generated("exact", kind="h2.Wire").stdout == auto.stdout
    source.write_text(original.replace("import frame", "from frame import Wire, scan").replace("frame.scan", "scan"))
    assert generated("exact", kind="Wire").stdout == auto.stdout
    source.write_text(original)
    source.write_text(source.read_text().replace("end == raw.byte_length()", "end <= raw.byte_length()"))
    for mode in ("--both", "--aot"):
        assert "1 passed" in run("test", mode, "replay_test.lsyn").stdout
    assert "passed" in generated("exact", status=1).stderr
