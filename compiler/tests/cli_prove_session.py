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
        for request, (code, expectation) in enumerate(edits, 1):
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
            assert set(source.parent.iterdir()) == before and source.read_text() == code
        proc.stdin.write(":quit\n")
        proc.stdin.flush()
        assert proc.wait(timeout=10) == int(failed)


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "sample.lsyn"
    broken = scalar.replace("return x + 1", "return x + 2")
    exercise(src, "root", [
        (scalar, "miss"), (scalar, "hit"),
        ("\n" + scalar.replace("return 1", "return 2"), "hit"),
        (scalar, "reset"), (broken, "E_POSTCONDITION"),
        (scalar, "miss"), ("\n\n" + broken, "E_POSTCONDITION"),
        (scalar, "miss"), (scalar.replace("253", "252", 1), "E_PRECONDITION"),
        (scalar, "miss"), (scalar.replace("result ==", "result !="), "E_POSTCONDITION"),
        (scalar, "miss"), (scalar, "hit"),
    ])
    for limit in (0, 1, 512):
        exercise(src, "root", [(scalar, "miss"), (scalar, "miss")], limit)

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

    nested = (examples / "protocol/header_nested.lsyn").read_text().split("function packet(")[0]
    exercise(src, "Envelope", [
        (nested, "miss"), (nested, "hit"),
        (nested.replace("WIDTH + 1", "WIDTH + 2"), "miss"),
        (nested.replace('b"I"', 'b"XY"'), "E_PROOF_UNKNOWN"),
        (nested, "miss"),
    ])
    src.unlink()
    for module in (examples / "edge/http/websocket").glob("*.lsyn"):
        (src.parent / module.name).write_bytes(module.read_bytes())
    coap = (examples / "edge/src/coap.lsyn").read_text()
    changed = coap.replace("@until(0xff)", "@until(0xfe)")
    exercise(src.parent / "coap.lsyn", "Packet", [
        (coap, "miss"), (changed, "partial"), (changed, "hit"), (coap, "partial"),
    ])
