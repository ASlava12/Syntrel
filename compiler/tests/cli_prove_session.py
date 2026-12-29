"""Differential checks against fresh proof processes, including failure locations."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
examples = Path(__file__).resolve().parents[2] / "examples"
scalar = """function leaf(x: UInt[8]) -> UInt[8]:
    requires x <= 253
    return x + 1

function mid(x: UInt[8]) -> UInt[8]:
    return leaf(x)

function root(x: UInt[8]) -> UInt[8]:
    requires x <= 253
    ensures result == x + 1
    return mid(x)

function other() -> Int:
    return 1
"""


def exercise(source, name, edits, budget=8 << 20):
    before = set(source.parent.iterdir()) | {source}
    source.write_text(edits[0][0])
    args = [cli, "prove", "--session", "--cache-bytes", str(budget), source, name]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True) as proc:
        failed = False
        previous_failed = False
        for request, (code, expectation, *details) in enumerate(edits, 1):
            if request > 1:
                source.write_text(code)
                proc.stdin.write(":reset\n" if expectation == "reset" else "\n")
            proc.stdin.write(":resources\n")
            proc.stdin.flush()
            lines = []
            for line in proc.stdout:
                if line.startswith("{"):
                    stats = json.loads(line)
                    break
                lines.append(line)
            else:
                raise AssertionError(lines)
            assert stats["requests"] == request and stats["semantic_bytes"] <= budget, stats
            fresh = subprocess.run([cli, "prove", source, name], capture_output=True, text=True, timeout=15)
            if expectation.startswith("E_"):
                failed = True
                assert fresh.returncode == 1 and expectation in fresh.stderr, fresh
                assert not stats["ok"] and not stats["semantic_bytes"], stats
                assert "".join(lines) == fresh.stderr, (lines, fresh)
            else:
                assert stats["ok"] and fresh.returncode == 0 and not fresh.stderr, (lines, fresh)
                summary = lines.pop()
                assert "".join(lines) == fresh.stdout, (lines, fresh)
                m = re.fullmatch(r"(\d+) reused, (\d+) checked, (\d+) cache bytes\n", summary)
                assert m, summary
                hits, checks, size = map(int, m.groups())
                assert size == stats["semantic_bytes"]
                if expectation == "hit":
                    assert hits and not checks, summary
                elif expectation == "partial":
                    assert hits and checks, summary
                else:
                    assert expectation in ("miss", "reset") and checks and not hits, summary
            # This command must not start a new request or change the snapshot.
            proc.stdin.write(":changes\n:resources\n")
            proc.stdin.flush()
            reasons = []
            for line in proc.stdout:
                if line.startswith("{"):
                    after = json.loads(line)
                    break
                reasons.append(line)
            else:
                raise AssertionError(reasons)
            for key in ("requests", "ok", "semantic_bytes"):
                assert after[key] == stats[key], (stats, after)
            text = "".join(reasons)
            assert "<prove:" not in text, text
            if not stats["ok"]:
                assert text == "Last request failed. Cache cleared.\n", text
            elif expectation == "hit":
                assert text == "No proofs rechecked.\n", text
            else:
                assert len(reasons) == checks and len(set(reasons)) == checks, reasons
                if not budget:
                    assert "cache disabled" in text, text
                elif budget == 1:
                    assert "insufficient cache budget" in text, text
                elif budget >= 8 << 20:
                    if request == 1:
                        assert "first request" in text, text
                    if previous_failed:
                        assert "previous request failed" in text, text
                    if expectation == "reset":
                        assert "cache reset" in text, text
                if name == "Envelope" and expectation == "partial":
                    # Rejected headers never decode the total length.
                    assert "sample::scan_Envelope" not in text and hits >= 86, (summary, text)
                for detail in details:
                    assert detail in text, (detail, text)
            previous_failed = not stats["ok"]
            assert set(source.parent.iterdir()) == before and source.read_text() == code
        proc.stdin.write(":quit\n")
        proc.stdin.flush()
        assert proc.wait(timeout=10) == int(failed)
        return stats["semantic_bytes"]


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "sample.lsyn"
    broken = scalar.replace("return x + 1", "return x + 2")
    exercise(src, "root", [
        (scalar, "miss"), (scalar, "hit"),
        ("\n" + scalar.replace("return 1", "return 2"), "hit"),
        (scalar, "reset"),
        (scalar.replace("return x + 1", "return 1 + x"), "miss", "dependency changed leaf"),
        (scalar.replace("result == x + 1", "result == 1 + x"), "miss", "root changed"),
        (broken, "E_POSTCONDITION"),
        (scalar, "miss"), ("\n\n" + broken, "E_POSTCONDITION"),
        (scalar, "miss"), (scalar.replace("253", "252", 1), "E_PRECONDITION"),
        (scalar, "miss"), (scalar.replace("result ==", "result !="), "E_POSTCONDITION"),
        (scalar, "miss"), (scalar, "hit"),
    ])
    for limit in (0, 1, 512):
        exercise(src, "root", [(scalar, "miss"), (scalar, "miss")], limit)

    # Keep oversized names out of argv and check that truncating
    # the explanation never prevents a hit on the very next request.
    long_name = "helper" + "z" * 66000
    long_code = scalar.replace("leaf", long_name)
    exercise(src, "root", [
        (long_code, "miss"),
        (long_code.replace("return x + 1", "return 1 + x"), "miss", "1 check omitted."),
        (long_code.replace("return x + 1", "return 1 + x"), "hit"),
    ])

    predicate = """from std import iter

function nonnegative(i: Int) -> Bool:
    requires i >= 0
    return i >= 0

function test(n: Int) -> Int:
    requires n >= 0
    ensures iter.all(range(n), nonnegative)
    return n
"""
    closure = predicate.replace(", nonnegative)", ", i => i < result)")
    exercise(src, "test", [
        (predicate, "miss"), (predicate, "hit"),
        (predicate.replace("return i >= 0", "return i > 0"), "E_POSTCONDITION"),
        (closure, "miss"), (closure, "hit"),
        (closure.replace("i < result", "i > result"), "E_POSTCONDITION"),
    ])

    # The helper's write is unreachable until the branch itself changes.
    guard = """function get(x: UInt[16]) -> Bytes:
    if x == 0:
        return b""
    return x.to_be_bytes()

function test(x: UInt[16]) -> Bytes:
    requires x == 0
    ensures result == b""
    return get(x)
"""
    skipped = guard.replace("to_be", "to_le")
    exercise(src, "test", [
        (guard, "miss"), (skipped, "hit"), (guard, "hit"), (skipped, "hit"),
        (skipped.replace("if x == 0", "if x > 0"), "E_POSTCONDITION"),
    ])
    # The read executes but rejects the length before decoding a word.
    short = """function test(borrow data: Bytes) -> UInt[16]:
    requires data.byte_length() == 0
    ensures result == 0
    return data.read_be_at::[UInt[16]](0).value_or(0)
"""
    little = short.replace("read_be", "read_le")
    exercise(src, "test", [
        (short, "miss"), (little, "hit"),
        (little.replace("length() == 0", "length() == 2"), "E_POSTCONDITION"),
    ])
    # Both directions are observed. A matching pair still needs a fresh
    # proof after reversal, while a one-sided change must be rejected.
    pair = """function test(x: UInt[16]) -> Bytes:
    ensures result.read_be_at::[UInt[16]](0).value_or(0) == x
    return x.to_be_bytes()
"""
    reverse = pair.replace("_be_", "_le_")
    exercise(src, "test", [
        (pair, "miss"), (reverse, "miss", "byte order changed"), (reverse, "hit"),
        (pair.replace("read_be", "read_le"), "E_POSTCONDITION"),
        (pair, "miss"), (pair.replace("to_be", "to_le"), "E_POSTCONDITION"),
    ])

    # Different paths consult different writes in the same helper.
    # An edit ignored for x == 1 must invalidate the two-path proof.
    branches = """function encode(x: UInt[16]) -> Bytes:
    if x == 1:
        return x.to_be_bytes()
    return x.to_be_bytes()

function test(x: UInt[16]) -> Bytes:
    requires x == 1
    ensures result.read_be_at::[UInt[16]](0).value_or(0) == x
    return encode(x)
"""
    second = branches.replace("\n    return x.to_be", "\n    return x.to_le")
    both = "requires x == 1 or x == 2"
    exercise(src, "test", [
        (branches, "miss"), (second, "hit"), (branches, "hit"),
        (branches.replace("requires x == 1", both), "miss"),
        (second.replace("requires x == 1", both), "E_POSTCONDITION"),
    ])

    nested = (examples / "protocol/header_nested.lsyn").read_text().split("function packet(")[0]
    edited = nested.replace("total: UInt[16]", "@little_endian\n    total: UInt[16]")
    exercise(src, "Envelope", [
        (nested, "miss"), (nested, "hit"),
        (edited, "partial", "byte order changed sample::encode_Envelope"),
        (edited, "hit"), (nested, "partial"),
        (nested.replace("WIDTH + 1", "WIDTH + 2"), "miss"),
        (nested.replace('b"I"', 'b"XY"'), "E_PROOF_UNKNOWN"),
        (nested, "miss"),
    ])
    wire = (examples / "edge/http/http2/frame.lsyn").read_text()
    order = wire.replace("size: UInt[24]", "@little_endian\n    size: UInt[24]")
    full = exercise(src, "Wire", [
        (wire, "miss"),
        (order, "partial", "Wire.payload", "byte order changed frame::encode_Header",
         "byte order changed frame::scan_Header"),
        (order, "hit"),
    ])
    # Scale the budget with this build's key sizes and file paths.
    # An error after a partial hit must clear even the retained subset.
    exercise(src, "Wire", [
        (wire, "miss"), (wire, "partial", "cache budget"),
        (order, "partial", "cache budget"),
        (order + "\nfunction broken(\n", "E_SYNTAX"),
        (wire, "miss"), (wire, "partial"), (wire, "reset"), (wire, "partial"),
    ], 3 * full // 4)
    src.unlink()
    for module in (examples / "edge/http/websocket").glob("*.lsyn"):
        (src.parent / module.name).write_bytes(module.read_bytes())
    coap = (examples / "edge/src/coap.lsyn").read_text()
    changed = coap.replace("@until(0xff)", "@until(0xfe)")
    exercise(src.parent / "coap.lsyn", "Packet", [
        (coap, "miss"), (changed, "partial", "coap::scan_Packet", "coap::encode_Packet"), (changed, "hit"), (coap, "partial"),
    ])
