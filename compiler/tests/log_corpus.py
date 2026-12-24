"""Shared deterministic JSON Lines cases for host and Linux tests."""
import json
import random


def record(message, **extra):
    return json.dumps(dict(level="INFO", message=message, **extra), separators=(",", ":")).encode()


def corpus():
    yield b""
    yield b'{"level":"ERROR","message":""}'
    yield b' \t{"mess\\u0061ge":"\\b\\f\\n\\r\\t\\/\\\\\\\"","level":"DEB\\u0055G"}\r\n'
    yield b'{"level":"WARN","message":"\\uD83C\\uDF33"}\n'
    rng = random.Random(202)
    valid = []
    for _ in range(32):
        item = {"level": rng.choice(["DEBUG", "INFO", "WARN", "ERROR"]),
                "message": "".join(rng.choices('a\r\n"\\ß🙂\0中', k=12)), "source": "тест"}
        valid.append(json.dumps(item, ensure_ascii=rng.choice([True, False])).encode())
    yield b"\r\n".join(valid)
    wide = record("wide", **{str(i): str(i) for i in range(256)})
    yield wide
    yield wide[:-1] + b',"255":"dup"}'
    yield wide[:-1] + b',"level":"dup"}'
    for count in (62, 63):
        yield record("", **{str(i): "x" for i in range(count)})
    # All keys below have equal UTF-8 length and suffix, deliberately
    # colliding in the filter. Distinct keys must retain their input order.
    neighbors = {f"{i:02}abc": str(i) for i in range(62)}
    yield record("collision", **neighbors)
    yield record("collision", **dict(list(neighbors.items())[:-1]))[:-1] + b',"00abc":"dup"}'
    yield b'{"level":"INFO","message":"ok","a":"","b":"","le\\u0076el":"WARN"}'
    yield b'{"level":"INFO","message":"ok","a":"","b":"","\\u0000":"","\\u0000":""}'
    yield b'{"level":"INFO","message":"ok","a":"","b":"","":"","":""}'
    yield b'{"level":"INFO","message":"ok","a":"","b":"","\\ud83c\\udf33":"","' + "🌳".encode() + b'":""}'
    yield record("\n"*4080)
    yield record("a\t"*100 + "🌳"*50 + "\0"*128)
    yield b'{"level":"INFO","message":"' + b'\\n'*128 + b'\\uD800"}'
    for n in (8192, 8193, 65537):
        yield record("a" * (n - len(record("")))) + b"\r\n"
    yield b"\xff" + b"x"*8192
    yield b"\xff" + b"x"*8191
    yield record("a" * (8192 - len(record("")))) + b"\r"
    prefix = record("ok") + b"\r\n"
    for bad in [b"", b"{}", b"[]", b"null", b'{"level":"INFO"}', b'{"message":"x"}',
                b'{"level":"info","message":"x"}', b'{"level":"INFO","message":1}',
                b'{"level":"INFO","message":"x","extra":{}}',
                b'{"level":"INFO","message":"x","level":"WARN"}',
                b'{"level":"INFO","message":"x","le\\u0076el":"WARN"}',
                record("x") + b" trailing", record("x")[:-1]+b",}", b"\xff", b"abc\xf0\x9f"]:
        yield prefix + bad + b"\n"
    for escape in [b"\\uD800", b"\\uDFFF", b"\\uD800\\u0061", b"\\u0z00", b"\\u03", b"\\Q", b"\x00"]:
        yield b'{"level":"INFO","message":"' + escape + b'"}\n'
