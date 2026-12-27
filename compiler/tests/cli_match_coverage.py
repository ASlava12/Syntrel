"""Unreachable patterns retain the earlier cases that proved coverage."""
import itertools
import random
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def program(subject, arms):
    return f"function read(item: {subject}) -> Int:\n    return match item:\n" + "".join(
        f"        case {arm}:\n            {i}\n" for i, arm in enumerate(arms))


def execute(*args, stdin="", ok=False):
    p = subprocess.run([cli, *args], input=stdin, text=True, capture_output=True, timeout=15)
    assert p.returncode == (0 if ok else 1), p
    if not ok:
        assert "error[E_PATTERN]: unreachable" in p.stderr, p
    return p.stderr


def locations(msg):
    return [(int(row), int(column)) for row, column in re.findall(r"main\.lsyn:(\d+):(\d+)", msg)]


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "main.lsyn"

    def check(subject, arms, *flags):
        src.write_text(program(subject, arms))
        return execute("check", *flags, src)

    simple = ["Some(_)", "Some(false)", "None"]
    msg = check("Option[Bool]", simple)
    assert locations(msg) == [(5, 14), (3, 14)] and "this earlier case covers" in msg, msg
    for cmd in ("start", "start-jit"):
        assert execute(cmd, src) == msg
    repl = execute("repl", stdin=src.read_text() + "\n")
    assert "<repl:1>:5:14" in repl and "<repl:1>:3:14" in repl, repl

    # Unguarded patterns shadow guarded ones. Earlier guards prove nothing.
    msg = check("Option[Bool]", ["Some(true) if true", "None", "Some(false)", "Some(true)", "Some(_)"])
    assert locations(msg) == [(11, 14), (7, 14), (9, 14)], msg
    assert "2 earlier cases together" in msg
    msg = check("Bool", ["true", "true if false", "false"])
    assert locations(msg) == [(5, 14), (3, 14)], msg
    src.write_text(program("Bool", ["true if false", "true", "false"]))
    execute("check", src, ok=True)

    # Alternatives in one previous arm are one cause. An unreachable
    # alternative in the current arm points to individual earlier choices.
    msg = check("Option[Bool]", ["Some(true) | Some(false)", "None", "Some(_)"])
    assert locations(msg) == [(7, 14), (3, 14)], msg
    msg = check("Option[Bool]", ["Some(true) | Some(false) | Some(_)", "None"])
    assert "2 earlier alternatives" in msg and locations(msg) == [(3, 41), (3, 14), (3, 27)], msg
    msg = check("Bool", ["true | false | true"])
    assert "this earlier alternative" in msg and locations(msg) == [(3, 29), (3, 14)], msg

    msg = check("List[Bool]", ["[]", "[true, *_]", "[false, *_]", "[*rest]"])
    assert locations(msg) == [(9, 14), (3, 14), (5, 14), (7, 14)], msg
    msg = check("Array[Bool, 100000]", ["[*_, true]", "[*_, false]", "[true, *_]"])
    assert locations(msg) == [(7, 14), (3, 14), (5, 14)], msg
    msg = check("Option[(Bool, Bool)]", ["None", "Some((_, true))", "Some((_, false))", "Some((true, _))"])
    assert locations(msg) == [(9, 14), (5, 14), (7, 14)], msg
    msg = check("Option[Int]", ["anything", "Some(42)"])
    assert locations(msg) == [(5, 14), (3, 14)], msg

    # A qualified nullary constructor should include the variant in the underline.
    src.write_text("enum Mode:\n    Run\n    Help\n" + program("Mode", ["Mode.Run", "Mode.Run", "Mode.Help"]))
    msg = execute("check", src)
    assert msg.count("^" * len("Mode.Run")) == 2, msg

    many = ["3", "2", "1", "0", "_"]
    brief = check("UInt[2]", many)
    full = check("UInt[2]", many, "--trace")
    assert "1 more covering pattern (use --trace" in brief and len(locations(brief)) == 4, brief
    assert locations(full) == [(11, 14), (3, 14), (5, 14), (7, 14), (9, 14)], full
    assert execute("check", "--session", src, stdin=":trace on\n:trace off\n:quit\n") == brief + full + brief

    # Independently enumerate the finite domain. The cited subset must
    # cover the entire target, even after speculative default backtracking.
    domain = set(itertools.product(["0", "1"], ["true", "false"]))
    patterns = {}
    for x, y in itertools.product(["0", "1", "_"], ["true", "false", "_"]):
        patterns[f"({x}, {y})"] = {(a, b) for a, b in domain if x in (a, "_") and y in (b, "_")}
    for first, second in itertools.permutations(patterns, 2):
        covered = patterns[first] | patterns[second]
        if covered == patterns[first]:
            continue
        for target in patterns:
            if patterns[target] <= covered:
                msg = check("(UInt[1], Bool)", [first, second, target], "--trace")
                bad, *causes = locations(msg)
                assert bad == (7, 14) and causes == sorted(set(causes)), msg
                prior = {(3, 14): patterns[first], (5, 14): patterns[second]}
                assert patterns[target] <= set().union(*(prior[site] for site in causes)), msg
                assert all(patterns[target] & prior[site] for site in causes), msg

    # Compare indexed arms with explicit sets. A cited row must have
    # no guard, and the reported rows together must cover the target.
    rng = random.Random(424)
    domain = set(range(4))
    for _ in range(300):
        seen, prior, arms = set(), {}, []
        for i in range(rng.randint(1, 7)):
            guard = rng.choice([False, False, True])
            values = rng.sample(range(4), rng.randint(1, 3))
            pattern = " | ".join(map(str, values))
            if rng.random() < 0.15:
                values = list(range(4))
                pattern = "_"
            arms.append(pattern + (" if false" if guard else ""))
            if set(values) <= seen:
                msg = check("UInt[2]", arms, "--trace")
                bad, *causes = locations(msg)
                assert bad == (3 + 2 * i, 14), (arms, msg)
                assert set(values) <= set().union(*(prior[site] for site in causes)), (arms, msg)
                break
            if not guard:
                seen.update(values)
                prior[3 + 2 * i, 14] = set(values)
        else:
            src.write_text(program("UInt[2]", arms))
            result = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=15)
            assert result.returncode == int(seen != domain), (arms, result)
            if seen != domain:
                assert "error[E_MATCH]" in result.stderr, (arms, result)
