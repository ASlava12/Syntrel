"""Reproduce the same property failure after deleting Bytes input chunks."""
from pathlib import Path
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
    source.write_text(source.read_text().replace("end == raw.byte_length()", "end <= raw.byte_length()"))
    for mode in ("--both", "--aot"):
        assert "1 passed" in run("test", mode, "replay_test.lsyn").stdout
