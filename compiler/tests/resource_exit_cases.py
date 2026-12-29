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


def local_trace(kind, first, inner, outer):
    events = []
    if kind == 0:
        errors = ["direct"]
    elif kind == 1:
        errors = ["value"]
    elif kind == 2:
        events.append("body local")
        errors = ["body local"] if first else []
    else:
        errors = ["left" if first else "right"]
    if kind in (1, 2):
        events.append("close inner")
        if inner:
            errors.append("inner")
        if not errors:
            errors.append("tail")
    events.append("close outer")
    if outer:
        errors.append("outer")
    return events + ["error " + error for error in errors]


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
    for case in product(range(4), flags, flags, flags):
        args = ", ".join(str(arg).lower() for arg in case)
        calls.append(f"check_local({args})")
        expected.extend((event, case) for event in local_trace(*case))
    for flag in flags:
        calls.append(f"check_snapshot({str(flag).lower()})")
        expected.append(("close setup", (flag,)))
    for flag in flags:
        calls.append(f"check_delivery({str(flag).lower()})")
        trace_lines = [str(flag).lower(), "release known", "changed", "false",
                       "release direct", str(not flag).lower(), "release stage"]
        expected.extend((line, ("delivery", flag)) for line in trace_lines)
        calls.append(f"check_optional({str(flag).lower()})")
        trace_lines = [str(not flag).lower(), "release optional", "cleared", "false",
                       "release optional direct", str(flag).lower(), "release optional stage",
                       "release wrapped", "release held"]
        expected.extend((line, ("optional", flag)) for line in trace_lines)
        calls.append(f"check_transfer({str(flag).lower()})")
        trace_lines = ["sent child", "release child"] if flag else []
        trace_lines.append("release parent")
        if flag:
            trace_lines.extend(["entered", "close child"])
        trace_lines.append("close parent")
        expected.extend((line, ("transfer", flag)) for line in trace_lines)
        calls.append(f"check_send({str(flag).lower()})")
        trace_lines = ["sent child", "release child", "sent nested", "release nested",
                       "true", "release result"] if flag else []
        trace_lines.append("send done")
        expected.extend((line, ("send", flag)) for line in trace_lines)
        calls.append(f"check_bundle({str(flag).lower()})")
        trace_lines = ["sent child", "release child"] if flag else []
        trace_lines.append("release spare")
        if flag:
            trace_lines.extend(["sent primary", "release primary"])
        trace_lines.append("release backup")
        expected.extend((line, ("bundle", flag)) for line in trace_lines)
        calls.append(f"check_named({str(flag).lower()})")
        chosen, other = ("first", "second") if flag else ("second", "first")
        trace_lines = ["sent " + chosen, "release " + chosen, "release " + other]
        if flag:
            trace_lines.extend(["sent child", "release child"])
        trace_lines.append("release other")
        expected.extend((line, ("named", flag)) for line in trace_lines)
        calls.append(f"check_rest({str(flag).lower()})")
        trace_lines = ["tag", "tag"]
        if flag:
            trace_lines.extend(["sent child", "release child"])
        trace_lines.append("release guard")
        expected.extend((line, ("rest", flag)) for line in trace_lines)
    return definitions + "\n".join(calls) + "\n", expected
