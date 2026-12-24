"""Exercise typed JSON directly on framed byte slices in all execution modes."""
import argparse
import json
from pathlib import Path
import random
import subprocess
import tempfile


def cases(rng, count):
    # Reject malformed UTF-8 before parsing even if an earlier byte already
    # violates the syntax or the document budget.
    for raw, expected in (
        (b'', 'invalid 0'), (b'x\xff', 'utf8 1'), (b'[[[[[\xfe', 'utf8 5'),
        (b'{"user_id":4}\xf0\x90\x80', 'utf8 13'), (b'{"key":"\xed\xa0\x80"}', 'utf8 8'),
        (b'{"x":1,"\\u0078":2}', 'duplicate 7'), (b'[[[[[]]]]]', 'depth 4'),
        (b'[' + b'0,' * 15 + b'0]', 'nodes 31'), (b'  {}', 'missing user_id 2'),
        (b'null', 'expected object 0'), (b'{"user_id":false}', 'expected number 11'),
        (b'{"user_id":1.0}', 'expected integer 11'), (b'{"user_id":256}', 'range 11'),
        (b'{"user_id":1,"label":"x","pair":[]}', 'length 2 0 32'),
        (b' {"user_id":0,"label":"x","pair":[0,0]}', 'constraint 1'),
    ):
        yield raw, expected
    atoms = ["", "a", "/", "\\", '"', "\n", "\0", "é", "猫", "🌳", "\u0301", "\U0010ffff"]
    for i in range(count):
        label = "".join(rng.choices(atoms, k=rng.randrange(16)))
        item = {"label": label, "user_id": rng.randint(1, 255),
                "pair": [rng.choice([-32768, 0, 32767]), rng.randint(-32768, 32767)]}
        if i % 3:
            item["tags"] = [label, ""] if i % 3 == 1 else None
        item["extra"] = [{"ignored": True}]
        raw = json.dumps(item, ensure_ascii=bool(i % 2), separators=(",", ":")).encode()
        # The derived encoder writes wire names, normalizes missing optional
        # fields to null, and omits the unknown field.
        yield raw, dict(user_id=item["user_id"], label=label, pair=item["pair"], tags=item.get("tags"))
        key = b'"user_id":'
        offset = raw.index(key) + len(key)
        end = raw.index(b",", offset)
        number = rng.choice([b"-1", b"256", b"18446744073709551616"])
        yield raw[:offset] + number + raw[end:], f"range {offset}"
        at = rng.randrange(len(raw)+1)
        damaged = raw[:at] + b"\xff" + raw[at:]
        try:
            damaged.decode()
        except UnicodeDecodeError as e:
            yield damaged, f"utf8 {e.start}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli")
    parser.add_argument("--seed", type=int, default=329)
    parser.add_argument("--count", type=int, default=100)
    args = parser.parse_args()
    source = Path(__file__).parent / "fixtures/json_byte_binding.lang"
    samples = list(cases(random.Random(args.seed), args.count))
    options = ["--steps", "100000000"]
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "frames"
        commands = [[args.cli, mode, *options, source] for mode in ("start", "start-jit")]
        for level in ("-O0", "-O2"):
            app = Path(work) / level
            subprocess.run([args.cli, "build", level, *options, source, app], check=True, timeout=60)
            commands.append([app])
        for start in range(0, len(samples), 768):
            batch = samples[start:start+768]
            path.write_bytes(b"".join(len(raw).to_bytes(2, "big")+raw for raw, _ in batch))
            baseline = None
            for cmd in commands:
                p = subprocess.run([*cmd, path], capture_output=True, timeout=90)
                rows = p.stdout.split(b"\n")
                if p.returncode or p.stderr or rows.pop() or len(rows) != len(batch):
                    raise AssertionError((cmd, start, p.returncode, p.stderr, len(rows), len(batch)))
                for i, ((raw, expected), row) in enumerate(zip(batch, rows)):
                    try:
                        if isinstance(expected, dict):
                            actual = json.loads(row, object_pairs_hook=list)
                            assert actual == list(expected.items()), actual
                        else:
                            assert row == expected.encode()
                        assert baseline is None or row == baseline[i]
                    except Exception as error:
                        raise AssertionError((cmd, args.seed, start+i, raw, expected, row)) from error
                baseline = rows
    print(f"{len(samples)} frames x 4 modes, seed={args.seed}")


if __name__ == "__main__":
    main()
