"""Generate bounded branch programs, check both verdicts, shrink semantic disagreements."""
import argparse
from itertools import product
from pathlib import Path
import random
import re
import subprocess
import tempfile
from typing import Callable, NamedTuple


class Expr(NamedTuple):
    text: str
    evaluate: Callable[[int, int, int], int]


class Branch(NamedTuple):
    test: Expr
    yes: Expr
    no: Expr


def generate(seed):
    rng = random.Random(seed)
    width = rng.randint(2, 4)
    k = rng.randint(1, width)
    cap = (1 << k) - 1
    mask = rng.choice([1, 3, 15, 85, 128, 170, 224, 255])
    shift = rng.choice([0, k, 7, 8, 9])
    ops = [
        Expr(f"n & {mask}", lambda n, x, y: n & mask),
        Expr(f"n >> {shift}", lambda n, x, y: n // (2 ** shift)),
        Expr("~n", lambda n, x, y: 255 - n),
        Expr(f"n ^ {mask}", lambda n, x, y: n ^ mask),
        Expr(f"n | {mask}", lambda n, x, y: n | mask),
        Expr("n | y", lambda n, x, y: n | y),
        Expr("n & x", lambda n, x, y: n & x),
        Expr("x * y", lambda n, x, y: x * y),
        Expr("(n & 127) + y", lambda n, x, y: n % 128 + y),
        Expr("((n & 15) << 4) | y", lambda n, x, y: n % 16 * 16 + y),
        Expr(f"n.try_as::[UInt[{k}]]().ok().value_or(1) as UInt[8]",
             lambda n, x, y: n if n <= cap else 1),
    ]
    tests = [
        Expr("x < y", lambda n, x, y: x < y),
        Expr("n == y", lambda n, x, y: n == y),
        Expr(f"n <= {cap}", lambda n, x, y: n <= cap),
        Expr(f"(n & {mask}) != 0", lambda n, x, y: bool(n & mask)),
    ]
    steps = []
    for _ in range(rng.randint(1, 3)):
        yes, no = rng.sample(ops, 2)
        steps.append(Branch(rng.choice(tests), yes, no))
        steps.append(rng.choice(ops))
    return width, steps


def evaluate(steps, x, y):
    n = x
    for step in steps:
        if isinstance(step, Branch):
            step = step.yes if step.test.evaluate(n, x, y) else step.no
        n = step.evaluate(n, x, y)
        assert 0 <= n <= 255
    return n


def source(width, steps, comparison, limit):
    typ = f"UInt[{width}]"
    lines = [f"function probe(a: {typ}, b: {typ}) -> UInt[8]:",
             f"    ensures result {comparison} {limit}",
             "    val x = a as UInt[8]", "    val y = b as UInt[8]", "    var n = x"]
    for step in steps:
        if isinstance(step, Branch):
            lines.extend([f"    if {step.test.text}:", f"        n = {step.yes.text}",
                          "    else:", f"        n = {step.no.text}"])
        else:
            lines.append(f"    n = {step.text}")
    lines.append("    return n")
    return "\n".join(lines) + f"""

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    for i in range({1 << width}):
        for j in range({1 << width}):
            val x = i.try_as::[{typ}]().ok().value_or(0)
            val y = j.try_as::[{typ}]().ok().value_or(0)
            console.write_bytes(probe(x, y).to_be_bytes())?
    return Ok(ExitStatus(0))
"""


def simplify(steps):
    for i, step in enumerate(steps):
        yield steps[:i] + steps[i+1:]
        if isinstance(step, Branch):
            for arm in (step.yes, step.no):
                yield steps[:i] + [arm] + steps[i+1:]


def shrink(steps, reproduces):
    # Each rewrite deletes an instruction or removes a branch. Restart
    # after each success because a later deletion can enable an earlier one.
    while True:
        smaller = next((s for s in simplify(steps) if reproduces(s)), None)
        if smaller is None:
            return steps
        steps = smaller


def execute(*command):
    return subprocess.run(command, capture_output=True, timeout=30)


def runtime(cli, src, mode):
    if mode.startswith("-O"):
        app = src.parent / "probe"
        build = execute(cli, "build", mode, src, app)
        if build.returncode:
            return build
        return execute(app)
    return execute(cli, mode, src)


def check(cli, src, seed, modes):
    width, steps = generate(seed)
    pairs = list(product(range(1 << width), repeat=2))
    expected = bytes(evaluate(steps, *pair) for pair in pairs)
    limit = max(expected)
    peak = pairs[expected.index(limit)]

    def fail(reason, comparison, pair, reproduces):
        def same(candidate):
            code = source(width, candidate, comparison, limit)
            src.write_text(code)
            return reproduces(candidate)
        reduced = shrink(steps, same)
        raise AssertionError(f"{reason}, seed {seed}, input {pair}\n"
                             + source(width, reduced, comparison, limit))

    def prove():
        return execute(cli, "prove", src, "probe")

    def witness(p):
        match = re.search(rb"counterexample \((\d+), (\d+)\): E_POSTCONDITION", p.stderr)
        if p.returncode == 1 and b"E_COUNTEREXAMPLE" in p.stderr and match:
            return tuple(map(int, match.groups()))
        return None

    for comparison in ("<", "<="):
        src.write_text(source(width, steps, comparison, limit))
        p = prove()
        if p.returncode == 0 and p.stdout.startswith(b"PROVED:"):
            assert not p.stderr, (seed, p)
            method = p.stdout
            if comparison == "<":
                fail("false proof", comparison, peak,
                     lambda s: evaluate(s, *peak) >= limit and prove().stdout == method)
        else:
            bad = witness(p)
            assert bad in pairs, (seed, p, src.read_text())
            allowed = limit - (comparison == "<")
            if evaluate(steps, *bad) <= allowed:
                fail("invalid counterexample", comparison, bad,
                     lambda s: evaluate(s, *bad) <= allowed and witness(prove()) == bad)

    # The non-strict bound is true for every input. Keep it enabled in
    # every backend and compare the emitted bytes, including their order.
    for mode in modes:
        p = runtime(cli, src, mode)
        if p.returncode and b"E_POSTCONDITION" in p.stderr:
            def failed(candidate):
                if any(evaluate(candidate, *args) > limit for args in pairs):
                    return False
                result = runtime(cli, src, mode)
                return result.returncode and b"E_POSTCONDITION" in result.stderr
            fail(f"{mode} rejected a valid bound", "<=", "full domain", failed)
        assert not p.returncode and len(p.stdout) == len(expected), (mode, seed, p, src.read_text())
        if p.stdout != expected:
            index = next(i for i, (x, y) in enumerate(zip(p.stdout, expected)) if x != y)
            pair = pairs[index]

            def mismatch(candidate):
                values = bytes(evaluate(candidate, *args) for args in pairs)
                if max(values) > limit:
                    return False
                result = runtime(cli, src, mode)
                return (not result.returncode and len(result.stdout) == len(values)
                        and result.stdout[index] != values[index])

            fail(f"{mode} output mismatch", "<=", pair, mismatch)
    return len(pairs), b"exhaustive" not in method


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--seed", type=int, default=984)
    parser.add_argument("--cases", type=int, default=24)
    parser.add_argument("--proof-only", action="store_true",
                        help="compare verdicts to Python without compiling or executing the driver")
    args = parser.parse_args()
    modes = () if args.proof_only else ("start", "start-jit", "-O0", "-O2")
    if args.cases < 1:
        parser.error("--cases must be positive")
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "main.lsyn"
        results = [check(args.cli.resolve(), path, seed, modes)
                   for seed in range(args.seed, args.seed + args.cases)]
    print(f"{len(results)} programs, {sum(n for n, _ in results)} inputs, "
          f"{sum(symbolic for _, symbolic in results)} symbolic proofs")
