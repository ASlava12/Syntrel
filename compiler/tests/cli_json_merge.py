"""Cross-check merge semantics, key order and subtree rebasing."""
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile


def merge(target, patch):
    if not isinstance(patch, dict):
        return patch
    result = target.copy() if isinstance(target, dict) else {}
    for key, value in patch.items():
        if value is None:
            result.pop(key, None)
        else:
            result[key] = merge(result.get(key), value)
    return result


def value(rng, depth):
    if depth and rng.random() < 0.65:
        if rng.random() < 0.25:
            return [value(rng, depth - 1) for _ in range(rng.randrange(4))]
        keys = rng.sample(["", "/", "a", "b", "雪", "~1", "\x00", '"'], rng.randrange(5))
        return {key: value(rng, depth - 1) for key in keys}
    return rng.choice([None, True, False, "猫", -10, 2**80, 0, "a\nb"])


def ordered(raw):
    return json.loads(raw, object_pairs_hook=lambda pairs: ("object", pairs),
                      parse_float=lambda n: ("number", n), parse_int=lambda n: ("number", n))


cli = Path(sys.argv[1]).resolve()
tests = Path(__file__).resolve().parent
fixture = tests / "fixtures/json_merge.lsyn"
example = tests.parents[1] / "examples/protocol/merge_json.lsyn"
with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "merge"
    subprocess.run([cli, "build", "-O2", fixture, app], check=True, timeout=60)
    for cmd in ([cli, "start", fixture], [cli, "start-jit", fixture], [app]):
        subprocess.run(cmd, check=True, timeout=40)
    subprocess.run([cli, "build", "-O2", example, app], check=True, timeout=60)
    rng = random.Random(908)
    inputs, expected = [], []
    for _ in range(500):
        target, patch = value(rng, 4), value(rng, 4)
        inputs.append(json.dumps(dict(target=target, patch=patch)))
        expected.append(ordered(json.dumps(merge(target, patch))))
    wire = "\n".join(inputs).encode()
    out = subprocess.run([app], input=wire, capture_output=True, check=True, timeout=30)
    assert [ordered(line) for line in out.stdout.splitlines()] == expected

    target = {str(i): [i, None] for i in range(5000)}
    patch = {str(i): None if i % 3 else {"v": i} for i in reversed(range(2500, 7500))}
    wire = json.dumps(dict(target=target, patch=patch)).encode()
    out = subprocess.run([app], input=wire, capture_output=True, check=True, timeout=30)
    assert ordered(out.stdout) == ordered(json.dumps(merge(target, patch)))

    depth = 1500
    before = b'{"a":' * depth + b'{"x":0,"y":1}' + b'}' * depth
    change = b'{"a":' * depth + b'{"x":null,"z":1e400}' + b'}' * depth
    wire = b'{"target":' + before + b',"patch":' + change + b'}'
    out = subprocess.run([app], input=wire, capture_output=True, check=True, timeout=30)
    assert out.stdout == b'{"a":' * depth + b'{"y":1,"z":1e400}' + b'}' * depth + b'\n'
