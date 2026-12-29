"""Cross-check ownership and cleanup on every exit of a two-iteration loop."""
from itertools import product, zip_longest
from pathlib import Path
import subprocess
import sys
import tempfile

from resource_exit_cases import definitions, resource_cases

cli = sys.argv[1]
flags = (False, True)


def execute(*command):
    p = subprocess.run(command, capture_output=True, text=True, timeout=60)
    assert p.returncode == 0 and not p.stderr, (command, p)
    return p.stdout.splitlines()


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "trial.lsyn"
    app = Path(work) / "app"
    program, expected = resource_cases()
    src.write_text(program)
    execute(cli, "build", "-O2", src, app)
    for command in [(cli, "start", src), (cli, "start-jit", src), (app,)]:
        actual = execute(*command)
        for i, (line, event) in enumerate(zip_longest(actual, expected)):
            assert event and line == event[0], (command, i, event, line)
    paths = {case for _, case in expected}
    assert len(paths) == 120
    print(f"{len(paths)} scenarios, {len(expected)} events per backend")

    # An error from the body or close leaves before a late defer can run.
    # An already registered defer reads the flag at cleanup time.
    guards = {
        "send": lambda a, b: a, "not send": lambda a, b: not a,
        "other": lambda a, b: b, "not other": lambda a, b: not b,
        "true": lambda a, b: True, "false": lambda a, b: False,
    }
    prefix = definitions.split("function trial(")[0]
    exits = (
        "pass",
        'attempt("body", stop)?',
        'with Output("inner", stop):\n            pass',
        "if stop:\n            continue",
        "if stop:\n            break",
        "if stop:\n            return Ok(())",
    )
    accepted = rejected = 0
    for exit_code, early, invert, first, last in product(exits, flags, flags, guards, guards):
        failures = set()
        for a, b, stop in product(flags, repeat=3):
            abort = stop and exit_code != "pass"
            transferred = guards[first](a, b)
            released = (early or not abort) and guards[last](a != invert, b)
            if transferred and released:
                failures.add("E_MOVE")
            if not transferred and not released:
                failures.add("E_RESOURCE")
        cleanup = f"""        defer:
            if {last}:
                Ticket.close(take ticket)
"""
        src.write_text(prefix + f"""function trial(x: Bool, y: Bool, other: Bool, stop: Bool) -> Result[Unit, List[Text]]:
    for bit in [x, y]:
        var send = bit
        val ticket = Ticket("loop")
{cleanup if early else ""}        if {first}:
            handoff(take ticket)
        {"send = not send" if invert else "pass"}
        {exit_code}
{"" if early else cleanup}    return Ok(())
""")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        if failures:
            rejected += 1
            assert p.returncode == 1 and any(f"error[{e}]" in p.stderr for e in failures), (src.read_text(), failures, p)
            if not early and first == "false" and last == "true":
                if exit_code.startswith("attempt"):
                    assert "if '?' exits here" in p.stderr and "'defer' before" in p.stderr, p
                elif exit_code.startswith("with"):
                    assert "if automatic close fails" in p.stderr and "'defer' before" in p.stderr, p
                else:
                    assert "automatic close" not in p.stderr and "'?' exits" not in p.stderr, p
        else:
            assert p.returncode == 0 and not p.stderr, (src.read_text(), p)
            accepted += 1
    assert (accepted, rejected) == (94, 770)
    print(f"{accepted} safe transfer policies accepted, {rejected} unsafe rejected")
