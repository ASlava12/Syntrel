"""Generate loop exits and predict observable cleanup without running Syntrel."""
from itertools import product
from pathlib import Path

fixture = Path(__file__).parent / "fixtures" / "resource_exits.lsyn"
definitions = fixture.read_text()
flags = (False, True)
names = ("one", "two")
NORMAL, CONTINUE, BREAK, RETURN, PROPAGATE = range(5)


def trace(route, target, action, leaf, outer):
    events, errors = [], []
    for name, sent in zip(names, (route, not route)):
        exit_kind = action if name == target else NORMAL
        if sent:
            events.extend(["sent " + name, "release " + name])
        events.extend(["body " + name, "defer " + name, "close " + name])
        if exit_kind == PROPAGATE:
            errors.append("body " + name)
        if name == leaf:
            errors.append(name)
        if exit_kind == NORMAL and not errors:
            events.append("after " + name)
        if not sent:
            events.append("release " + name)
        if errors or exit_kind in (BREAK, RETURN):
            break
    if not errors and exit_kind != RETURN:
        events.append("done")
    events.append("close root")
    if outer:
        errors.append("root")
    events.extend(["error " + error for error in errors] or ["ok"])
    return events


def boundary_trace(body, inner, setup, outer, recover):
    # The child may fail independently of its enclosing setup. Only
    # a successful child reaches the explicit Err in the setup block.
    events = ["body work", "close inner", "close setup", "live parent"]
    errors = ["body work"] if body == 1 else []
    if inner:
        errors.append("inner")
    if body == 2 and not errors:
        errors.append("setup rejected")
    if setup:
        errors.append("setup")
    if not errors:
        events.extend(["sent new", "release new"])
    elif recover:
        events.extend("handled " + error for error in errors)
        errors.clear()
    if not errors:
        events.append("resumed")
    events.extend(["close outer", "release parent"])
    if outer:
        errors.append("outer")
    events.extend(["error " + error for error in errors] or ["ok"])
    return events


def resource_cases():
    calls, expected = [], []
    for case in product(flags, names, (NORMAL, CONTINUE, BREAK, RETURN, PROPAGATE), ("none", *names), flags):
        route, target, action, leaf, outer = case
        calls.append(f'check_case({str(route).lower()}, "{target}", {action}, "{leaf}", {str(outer).lower()})')
        expected.extend((event, case) for event in trace(*case))
    for case in product(range(3), flags, flags, flags, flags):
        args = ", ".join(str(arg).lower() for arg in case)
        calls.append(f"check_boundary({args})")
        expected.extend((event, case) for event in boundary_trace(*case))
    return definitions + "\n".join(calls) + "\n", expected
