"""Check the Syntrel Sv39 encoders and the kernel's bounded copy policy."""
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
function copies():
    assert write_source(0, 4096, 4095, 2, 1239, 2263) == 8191
    assert write_source(0, 4096, 4095, 2, 1239, 1239) == 0
    assert write_source(0, 4096, 4095, 2, 1107, 2263) == 0
    assert write_source(0, 4096, 0, 64, 1239, 1239) == 4096
    assert write_source(0, 4096, 0, 65, 1239, 1239) == 0
    assert write_source(0, 4096, 0, 0, 1239, 1239) == 0
    assert write_source(0, 4097, 0, 1, 1239, 1239) == 0
    assert write_source(1, 4096, 0, 1, 1239, 1239) == 0
    assert write_source(0, 4096, 18446744073709551615, 2, 1239, 1239) == 0
    assert write_source(0, 4096, 0, 18446744073709551615, 1239, 1239) == 0
"""
with tempfile.TemporaryDirectory() as work:
    test = Path(work) / "translation.lsyn"
    test.write_text(src.read_text() + cases)
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([cli, "test", mode, test], timeout=30)
        assert b"2 passed, 0 failed" in output, output
