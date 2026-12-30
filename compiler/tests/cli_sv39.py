"""Check Sv39 address layouts, descriptors and the kernel stack copy policy."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
src = Path(__file__).resolve().parents[2] / "examples/kernel/riscv64/memory.lsyn"
cases = """
@test
function encoding():
    assert sv39.root(0).value_or(0) == 9223372036854775808
    assert sv39.root(4096).value_or(0) == 9223372036854775809
    assert sv39.table(4096).value_or(0) == 1025
    assert sv39.table(72057594037923840).value_or(0) == 18014398509480961
    assert sv39.user_page(4096).value_or(0) == 1107
    assert sv39.user_page(4096, true).value_or(0) == 1239
    assert sv39.user_page(4096, false, true).value_or(0) == 1115
    assert sv39.user_page(4096, true, true) == None
    assert not sv39.matches(0, 4096, true, true)
    assert sv39.user_page(4095) == None
    assert sv39.table(4097) == None
    assert sv39.root(1) == None
    assert sv39.root(72057594037927936) == None
    assert sv39.table(72057594037927936) == None
    assert sv39.user_page(72057594037927936) == None

@test
function addresses():
    assert sv39.split(0) == Some(sv39.VirtualAddress(0, 0, 0, 0))
    assert sv39.split(0x3fffffffff) == Some(sv39.VirtualAddress(255, 511, 511, 4095))
    assert sv39.split(0x4000000000) == None
    assert sv39.split(0xffffffbfffffffff) == None
    assert sv39.split(0xffffffc000000000) == Some(sv39.VirtualAddress(256, 0, 0, 0))
    assert sv39.split(0xffffffffffffffff) == Some(sv39.VirtualAddress(511, 511, 511, 4095))
    assert sv39.split(0x801e0000) == Some(sv39.VirtualAddress(2, 0, 480, 0))
    assert sv39.join(sv39.VirtualAddress(256, 0, 0, 0)) == 0xffffffc000000000
    assert sv39.join(sv39.VirtualAddress(511, 511, 511, 4095)) == 0xffffffffffffffff

@test
function windows():
    assert sv39.fits_leaf(0, 512)
    assert not sv39.fits_leaf(0, 513)
    assert not sv39.fits_leaf(0, 0)
    assert not sv39.fits_leaf(1, 1)
    assert not sv39.fits_leaf(0x4000000000, 1)
    assert not sv39.fits_leaf(0xffffffbffffff000, 1)
    assert sv39.fits_leaf(0x3ffffff000, 1)
    assert not sv39.fits_leaf(0x3ffffff000, 2)
    assert sv39.fits_leaf(0xfffffffffffff000, 1)
    assert not sv39.fits_leaf(0xfffffffffffff000, 2)
    assert not sv39.fits_leaf(0, 0xffffffffffffffff)
    assert sv39.fits_leaf(0x801e0000, 16)

function prepared(bottom: UInt[64], top: UInt[64]) -> Bool:
    val (satp, _, _, _, _, _) = descriptors(bottom, top, 4096, 16384, 20480, 24576)
    return satp != 0

@test
function stack_windows():
    val (_, middle, leaf, code, data, stack) = descriptors(0x801e0000, 0x801f0000, 4096, 16384, 20480, 24576)
    assert sv39.decode_at(middle, 2) == Some(sv39.Entry(2, sv39.EntryKind.Table))
    assert sv39.decode_at(leaf, 1) == Some(sv39.Entry(3, sv39.EntryKind.Table))
    assert sv39.decode_at(code, 0) == Some(sv39.Entry(4, sv39.EntryKind.ReadExecute))
    assert sv39.decode_at(data, 0) == Some(sv39.Entry(5, sv39.EntryKind.ReadOnly))
    assert sv39.decode_at(stack, 0) == Some(sv39.Entry(6, sv39.EntryKind.ReadWrite))
    assert prepared(0x801e0000, 0x801f0000)
    assert prepared(0x801ec000, 0x801f0000)
    assert prepared(0x1f0000, 0x200000)
    assert not prepared(0x1f1000, 0x201000)
    assert not prepared(0x4000000000, 0x4000010000)
    assert not prepared(0xfffffffffffff000, 0)
    assert not prepared(1, 65536)
    assert not prepared(0, 4097)
    assert not prepared(4096, 4096)

function copy_source(base: UInt[64], physical: UInt[64], address: UInt[64], count: UInt[64], first: UInt[64], last: UInt[64]) -> UInt[64]:
    val (valid, source) = write_source(base, physical, address, count, first, last, 0x100000, 0x8000000000000100, 0x40401, 0x40801)
    assert valid == 1
    return source

@test
function path_failures():
    # A bad path takes precedence even for an empty request.
    assert write_source(0, 4096, 0, 0, 0, 0, 0x100000, 0, 0x40401, 0x40801) == (0, 0)
    assert write_source(0, 4096, 0, 1, 1239, 1239, 0xffffffffffffffff, 0, 0, 0) == (0, 0)
    assert write_source(0, 4096, 0, 1, 1239, 1239, 0x100000, 0x8000000000000100, 0x40801, 0x40401) == (0, 0)
    assert write_source(0, 4096, 0, 1, 1239, 1239, 0x100000, 0x8000000000000100, 0x40401, 0x40801) == (1, 4096)
    assert write_source(0, 4096, 0, 1, 0, 1239, 0x100000, 0x8000000000000100, 0x40401, 0x40801) == (1, 0)
    assert copy_source(0, 0x100000, 0, 1, 0x400d7, 0x400d7) == 0
    assert copy_source(0, 0xff000, 4095, 2, 0x3fcd7, 0x400d7) == 0
    assert copy_source(0, 0xff000, 4095, 1, 0x3fcd7, 0x3fcd7) == 0xfffff

@test
function copies():
    assert copy_source(0xffffffffffff0000, 4096, 0xffffffffffffffff, 1, 16599, 16599) == 69631
    assert copy_source(0, 4096, 4095, 2, 1239, 2263) == 8191
    assert copy_source(0, 4096, 4095, 2, 1239, 1239) == 0
    assert copy_source(0, 4096, 4095, 2, 1107, 2263) == 0
    assert copy_source(0, 4096, 0, 64, 1239, 1239) == 4096
    assert copy_source(0, 4096, 0, 65, 1239, 1239) == 0
    assert copy_source(0, 4096, 0, 0, 1239, 1239) == 0
    assert copy_source(0, 4097, 0, 1, 1239, 1239) == 0
    assert copy_source(1, 4096, 0, 1, 1239, 1239) == 0
    assert copy_source(0, 4096, 18446744073709551615, 2, 1239, 1239) == 0
    assert copy_source(0, 4096, 0, 18446744073709551615, 1239, 1239) == 0
"""
with tempfile.TemporaryDirectory() as work:
    test = Path(work) / "translation.lsyn"
    # Exercise every bit position in both halves. Build
    # expected values using division, independently of the source masks.
    checks = ["@test", "function positions():"]
    for i in range(64):
        for addr in (1 << i, (2**64 - 1) ^ (1 << i)):
            if 2**38 <= addr < 2**64 - 2**38:
                checks.append(f"    assert sv39.split({addr}) == None")
            else:
                fields = [addr // 2**k % 512 for k in (30, 21, 12)] + [addr % 4096]
                expected = "sv39.VirtualAddress(" + ", ".join(map(str, fields)) + ")"
                checks.append(f"    assert sv39.split({addr}) == Some({expected})")
                checks.append(f"    assert sv39.join({expected}) == {addr}")
    test.write_text(src.read_text() + cases + "\n".join(checks) + "\n")
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([cli, "test", mode, test], timeout=30)
        assert b"7 passed, 0 failed" in output, output

    contracts = Path(__file__).parent / "fixtures/sv39_contracts.lsyn"
    for name in ("accepted", "round_trip", "contained", "layout", "empty", "oversized", "misaligned", "gap"):
        proof = subprocess.check_output([cli, "prove", contracts, name], timeout=15)
        assert b"PROVED:" in proof, proof
    test.write_text(contracts.read_text().replace("address >> 30", "address >> 29"))
    wrong = subprocess.run([cli, "prove", test, "layout"], timeout=15, capture_output=True)
    assert wrong.returncode and b"E_COUNTEREXAMPLE" in wrong.stderr, wrong
    if b"riscv64-none\t" in subprocess.check_output([cli, "targets"]):
        for name in ("round_trip", "layout"):
            report = subprocess.check_output([cli, "emit-object", contracts, name, Path(work) / f"{name}.o",
                                              "riscv64-none", "--stack-guard", "--report"])
            assert b"runtime" not in report and b"undefined" not in report, report

    entries = contracts.with_name("sv39_entries.lsyn")
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([cli, "test", mode, entries], timeout=30)
        assert b"3 passed, 0 failed" in output, output
    for name in ("rebuild", "reserved", "bad_level", "page_number"):
        proof = subprocess.check_output([cli, "prove", entries, name], timeout=15)
        assert b"PROVED:" in proof, proof
    if b"riscv64-none\t" in subprocess.check_output([cli, "targets"]):
        for name in ("rebuild", "bad_level"):
            report = subprocess.check_output([cli, "emit-object", entries, name, Path(work) / f"{name}.o",
                                              "riscv64-none", "--stack-guard", "--report"])
            assert b"runtime" not in report and b"undefined" not in report, report

    # Complement of the four accepted flags, for arbitrary PPNs.
    allowed = (1, 83, 91, 215)
    for lower, upper in zip((-1, *allowed), (*allowed, 1024)):
        test.write_text(f"""from std import sv39
function rejected(raw: UInt[64]) -> Bool:
    requires (raw >> 54) == 0
    requires (raw & 1023) >= {lower + 1}
    requires (raw & 1023) <= {upper - 1}
    ensures not result
    match sv39.decode(raw):
        case Some(_):
            return true
        case None:
            return false
""")
        proof = subprocess.check_output([cli, "prove", test, "rejected"], timeout=15)
        assert b"PROVED:" in proof, (lower, upper, proof)

    # Keep the PPN symbolic for every supported kind and walk level.
    for flags in allowed:
        for level in range(3):
            expect = "result" if (flags == 1) == (level > 0) else "not result"
            test.write_text(f"""from std import sv39
function level_check(raw: UInt[64]) -> Bool:
    requires (raw >> 54) == 0
    requires (raw & 1023) == {flags}
    ensures {expect}
    match sv39.decode_at(raw, {level}):
        case Some(_):
            return true
        case None:
            return false
""")
            proof = subprocess.check_output([cli, "prove", test, "level_check"], timeout=15)
            assert b"PROVED:" in proof, (flags, level, proof)

    path = contracts.with_name("sv39_path.lsyn")
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([cli, "test", mode, path], timeout=30)
        assert b"1 passed, 0 failed" in output, output
    for name in ("translated", "wrong_root", "wrong_upper", "wrong_middle", "wrong_leaf"):
        proof = subprocess.check_output([cli, "prove", path, name], timeout=15)
        assert b"PROVED:" in proof, proof
    test.write_text("""from std import sv39
function fake() -> sv39.CheckedPath:
    return sv39.CheckedPath(sv39.Tables(4096, 8192, 12288), 0)
""")
    invalid = subprocess.run([cli, "check", test], capture_output=True, timeout=15)
    assert invalid.returncode and b"E_VISIBILITY" in invalid.stderr, invalid
