"""Generate valid dependent JSON edits and compare every intermediate value."""
import copy
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile


def token(name):
    return "/" + str(name).replace("~", "~0").replace("/", "~1")


def paths(value, path=""):
    yield path, value
    if isinstance(value, (list, dict)):
        for k, item in (enumerate(value) if isinstance(value, list) else value.items()):
            yield from paths(item, path + token(k))


def sample(rng):
    return copy.deepcopy(rng.choice([None, True, 0, "雪", {"x": []}, [1, {}, None], {"a/b": {"~": 2}}]))


def generate(rng):
    initial = {"items": [sample(rng), sample(rng)], "": {}, "~x": [1], "end": 42}
    value = copy.deepcopy(initial)
    ops = []
    for _ in range(12):
        all_nodes = list(paths(value))
        path, parent = rng.choice([(p, v) for p, v in all_nodes if isinstance(v, (list, dict))])
        array = isinstance(parent, list)
        op = rng.choice(["add", "replace", "remove", "copy", "move", "test"]) if parent else "add"
        key = rng.randrange(len(parent)) if array and parent else rng.choice(list(parent)) if parent else None
        entry = {"op": op}
        if op in ("add", "move", "copy"):
            if op == "move":
                entry["from"] = path + token(key)
                item = parent.pop(key)
            elif op == "copy":
                source, item = rng.choice(all_nodes[1:])
                entry["from"] = source
                item = copy.deepcopy(item)
            else:
                item = sample(rng)
                entry["value"] = copy.deepcopy(item)
            if array:
                key = rng.randrange(len(parent) + 1)
                parent.insert(key, item)
                if key == len(parent) - 1 and rng.randrange(2):
                    key = "-"
            else:
                key = rng.choice(["", "a/b", "~x", "0", "雪", "-"])
                parent[key] = item
        elif op == "replace":
            parent[key] = sample(rng)
            entry["value"] = copy.deepcopy(parent[key])
        elif op == "remove":
            parent.pop(key)
        else:
            entry["value"] = copy.deepcopy(parent[key])
        entry["path"] = path + token(key)
        ops.append(entry)
        yield json.dumps(dict(target=initial, patch=ops)), json.dumps(value, sort_keys=True)


cli = Path(sys.argv[1]).resolve()
tests = Path(__file__).resolve().parent
fixture = tests / "fixtures/json_patch.lsyn"
example = tests.parents[1] / "examples/protocol/patch_json.lsyn"
with tempfile.TemporaryDirectory() as work:
    defaults = fixture.with_name("json_defaults.lsyn")
    default_app = Path(work) / "defaults"
    subprocess.run([cli, "build", "-O2", defaults, default_app], check=True, timeout=60)
    for cmd in ([cli, "start", defaults], [cli, "start-jit", defaults], [default_app]):
        subprocess.run(cmd, check=True, timeout=45)

    updates = fixture.with_name("json_updates.lsyn")
    app = Path(work) / "typed"
    subprocess.run([cli, "build", "-O2", updates, app], check=True, timeout=60)
    for cmd in ([cli, "start", updates], [cli, "start-jit", updates], [app]):
        subprocess.run(cmd, check=True, timeout=45)
    reject = Path(work) / "reject.lsyn"
    for traits, call, required in [
        ("Deserialize", "json.to_document(site)", "Serialize"),
        ("Serialize", "json.patched(site, changes)", "Deserialize"),
        ("Deserialize", "json.merged(site, changes)", "Serialize"),
    ]:
        reject.write_text(f"""from std import json
@derive({traits})
struct Site:
    port: Int
function probe(site: Site, changes: json.Document):
    ignore {call}
""")
        out = subprocess.run([cli, "check", reject], capture_output=True, text=True, timeout=15)
        assert out.returncode == 1 and "E_DERIVE" in out.stderr and "reject.lsyn:6:" in out.stderr, out
        assert f"@derive({required})" in out.stderr, out

    update = tests.parents[1] / "examples/protocol/update_site.lsyn"
    subprocess.run([cli, "build", "-O2", update, app], check=True, timeout=60)
    requests = [json.dumps(dict(current=dict(host="example.test"), changes=[])),
                json.dumps(dict(current=dict(host="example.test", port=80),
                                changes=[dict(op="remove", path="/port")]))]
    sites = [dict(host="example.test", port=443)] * 2
    for port in [1, 80, 443, 65535, 0, 65536]:
        request = dict(current=dict(host="example.test", port=8080),
                       changes=[dict(op="replace", path="/port", value=port)])
        if port in (0, 65536):
            out = subprocess.run([app], input=json.dumps(request).encode(), capture_output=True, timeout=15)
            assert out.returncode == 1 and not out.stdout and b"Binding" in out.stderr, out
        else:
            requests.append(json.dumps(request))
            sites.append(dict(host="example.test", port=port))
    out = subprocess.run([app], input="\n".join(requests).encode(), capture_output=True, check=True, timeout=20)
    assert [json.loads(row) for row in out.stdout.splitlines()] == sites

    app = Path(work) / "patch"
    subprocess.run([cli, "build", "-O2", fixture, app], check=True, timeout=60)
    for cmd in ([cli, "start", fixture], [cli, "start-jit", fixture], [app]):
        subprocess.run(cmd, check=True, timeout=45)
    subprocess.run([cli, "build", "-O2", example, app], check=True, timeout=60)
    rng = random.Random(909)
    cases = [case for _ in range(100) for case in generate(rng)]
    wire = "\n".join(raw for raw, _ in cases).encode()
    out = subprocess.run([app], input=wire, capture_output=True, timeout=45)
    actual = out.stdout.splitlines()
    assert len(actual) == len(cases) and out.returncode == 0, (len(actual), out.stderr, cases[len(actual):len(actual)+1])
    for (raw, expected), line in zip(cases, actual):
        assert json.dumps(json.loads(line), sort_keys=True) == expected, (raw, expected, line)

    # Removing a root emits no document, while a replacement null emits one.
    wire = b'{"target":{},"patch":[{"op":"remove","path":""}]}\n{"target":null,"patch":[]}'
    out = subprocess.run([app], input=wire, capture_output=True, check=True, timeout=10)
    assert out.stdout == b"null\n"
    depth = 1500
    initial = b"[" * depth + b"0" + b"]" * depth
    op = b'{"op":"replace","path":"' + b"/0" * depth + b'","value":-0.00}'
    wire = b'{"target":' + initial + b',"patch":[' + op + b']}'
    out = subprocess.run([app], input=wire, capture_output=True, check=True, timeout=30)
    assert out.stdout == initial.replace(b"0", b"-0.00") + b"\n"

    # Equal scientific spellings without converting to a host floating point type.
    numbers = []
    for _ in range(250):
        coefficient = rng.randrange(1, 10**30)
        exponent = rng.randrange(-10000, 10000)
        zeros = rng.randrange(1, 16)
        sign = rng.choice(["", "-"])
        left = f"{sign}{coefficient}.00e{exponent:+}"
        right = f"{sign}{coefficient}{'0' * zeros}E{exponent - zeros:+}"
        numbers.append(f'{{"target":{left},"patch":[{{"op":"test","path":"","value":{right}}}]}}')
    out = subprocess.run([app], input="\n".join(numbers).encode(), capture_output=True, check=True, timeout=15)
    assert len(out.stdout.splitlines()) == len(numbers)
