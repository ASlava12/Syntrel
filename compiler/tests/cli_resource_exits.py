"""Cross-check ownership and cleanup on every exit of a two-iteration loop."""
from itertools import permutations, product, zip_longest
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
    assert len(paths) == 120 + 48 + 32 + 8 * 2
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

    # Only a success value already in flight is at risk during unwind.
    # An unknown Result must be considered a possible success.
    factory = prefix + """function make() -> Result[Ticket, List[Text]]:
    return Ok(Ticket("new"))

function create(flag: Bool) -> Result[Ticket, List[Text]]:
"""
    for body in [
        """    with Output("setup", flag):
        return Ok(Ticket("new"))""",
        """    with Output("setup", flag):
        return make()""",
        """    with Output("setup", flag):
        return match flag:
            case true:
                Err(["early"])
            case false:
                Ok(Ticket("new"))""",
        """    val stage = do -> Result[Ticket, List[Text]]:
        with Output("setup", flag):
            return Ok(Ticket("new"))
        Err(["unused"])
    return take stage""",
        """    with Output("setup", flag):
        val local = do -> Result[Ticket, List[Text]]:
            Ok(Ticket("new"))
        return take local""",
    ]:
        src.write_text(factory + body + "\n")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        assert p.returncode == 1 and "error[E_RESOURCE]" in p.stderr, (body, p)
        assert "finish this context before preparing the success value" in p.stderr, p

    for body, message in [
        ("""    val stage: Result[Ticket, List[Text]] = with Output("setup", flag):
        Ok(Ticket("new"))
    return take stage""", "close failure could discard"),
        ("""    val ticket = with Output("setup", flag):
        Ticket("new")
    return Ok(take ticket)""", "resource produced by this block"),
    ]:
        src.write_text(factory + body + "\n")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        assert p.returncode == 1 and "error[E_RESOURCE]" in p.stderr, (body, p)
        assert message in p.stderr and "<block result" not in p.stderr, p

    src.write_text(factory + """    with Output("setup", flag):
        if flag:
            return Err(["early"])
    return make()

match create(false):
    case Ok(owner):
        Ticket.close(take owner)
    case Err(_):
        assert false
match create(true):
    case Ok(owner):
        Ticket.close(take owner)
        assert false
    case Err(errors):
        assert errors == ["early", "setup"]
""")
    assert execute(cli, "start", src) == ["close setup", "release new", "close setup"]

    # A nested Result carries a handling obligation even without a resource.
    for early in (True, False):
        src.write_text(prefix + f"""function nested(flag: Bool) -> Result[Result[Int, Bool], List[Text]]:
    with Output("setup", flag):
        {"return Ok(Ok(7))" if early else "pass"}
{"" if early else "    return Ok(Ok(7))"}
""")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        if early:
            assert p.returncode == 1 and "error[E_RESOURCE]" in p.stderr and "unhandled Result" in p.stderr, p
        else:
            assert p.returncode == 0 and not p.stderr, p

    # Even a single possible Ok must invalidate the proof. Nested Result
    # permits explicit handling before reassignment, unlike a bare owner.
    nested = prefix + """function replace(inout r: Result[Result[Int, Bool], List[Text]]):
    ignore r
    r = Ok(Ok(7))

function uncertain(flag: Bool) -> Result[Result[Int, Bool], List[Text]]:
    with Output("setup", flag):
"""
    for value, valid in (('Err(["later"])', True), ("Ok(Ok(7))", False)):
        for path in [
            """        var r: Result[Result[Int, Bool], List[Text]] = Err(["start"])
        if flag:
            ignore r
            r = VALUE
        return r""",
            """        var r: Result[Result[Int, Bool], List[Text]] = Err(["start"])
        for bit in [flag, true]:
            ignore r
            r = VALUE
        return r""",
            """        val r: Result[Result[Int, Bool], List[Text]] = match flag:
            case true:
                Err(["early"])
            case false:
                VALUE
        return r""",
            """        val r = do -> Result[Result[Int, Bool], List[Text]]:
            if flag:
                return VALUE
            Err(["late"])
        return r""",
            """        val r: Result[Result[Int, Bool], List[Text]] = with Output("inner", flag):
            VALUE
        return r""",
        ]:
            src.write_text(nested + path.replace("VALUE", value) + "\n")
            p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
            if valid:
                assert p.returncode == 0 and not p.stderr, (path, p)
            else:
                assert p.returncode == 1 and "error[E_RESOURCE]" in p.stderr, (path, p)

    for write in ["if flag:\n            defer:\n                replace(inout r)",
                  "replace(inout r)", "if flag:\n            replace(inout r)",
                  "for bit in [flag, true]:\n            replace(inout r)"]:
        src.write_text(nested + f"""        var r: Result[Result[Int, Bool], List[Text]] = Err(["start"])
        {write}
        return r
""")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        assert p.returncode == 1 and "error[E_RESOURCE]" in p.stderr, (write, p)

    # Either branch can execute. A reachable Err or None abandons the
    # earlier argument, whether it is a resource or an unhandled Result.
    delivery = prefix + definitions[definitions.index("function change_status("):definitions.index("function deliver(")]
    delivery += definitions[definitions.index("function clear_optional("):definitions.index("function optional_delivery(")]
    delivery += """function handle_result(first: Result[Bool, List[Text]], flag: Bool):
    ignore first

"""
    def verify_delivery(body, error=None, *, option=False):
        result, end = ("Option[Bool]", "Some(true)") if option else ("Result[Unit, List[Text]]", "Ok(())")
        src.write_text(delivery + f"function trial(flag: Bool) -> {result}:\n{body}\n    return {end}\n")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        if error:
            assert p.returncode == 1 and f"error[{error}]" in p.stderr, (body, p)
        else:
            assert p.returncode == 0 and not p.stderr, (body, p)

    consumers = [
        ('    val t = Ticket("held")\n    finish_ticket(take t, ready?)', "E_RESOURCE"),
        ("    handle_result(Ok(true), ready?)", "E_MUST_USE"),
    ]
    for option, left, right, (consumer, error) in product(flags, flags, flags, consumers):
        kind = "Option[Bool]" if option else "Result[Bool, List[Text]]"
        success, failure = ("Some(false)", "None") if option else ("Ok(false)", 'Err(["failed"])')
        a, b = (success if ok else failure for ok in (left, right))
        for setup in [
            f"""    val ready: {kind} = match flag:
        case true:
            {a}
        case false:
            {b}""",
            f"""    val ready = do -> {kind}:
        if flag:
            return {a}
        {b}""",
            f"""    var ready: {kind} = {a}
    if flag:
        ignore ready
        ready = {b}""",
            f"""    var ready: {kind} = {a}
    for bit in [flag, true]:
        if bit:
            break
        ignore ready
        ready = {b}""",
        ]:
            verify_delivery(setup + "\n" + consumer, None if left and right else error, option=option)

    for setup in [
        """    var ready: Result[Bool, List[Text]] = Ok(true)
    ignore change_status(inout ready)""",
        """    var ready: Result[Bool, List[Text]] = Ok(true)
    if flag:
        defer:
            ignore change_status(inout ready)""",
        """    val ready: Result[Bool, List[Text]] = with Output("setup", flag):
        Ok(true)""",
        """    val ready = do -> Result[Bool, List[Text]]:
        with Output("setup", flag):
            return Ok(true)
        Ok(false)""",
        """    val ready = do -> Result[Bool, List[Text]]:
        with Output("setup", flag):
            pass
        Ok(true)""",
        """    val ready = do -> Result[Bool, List[Text]]:
        attempt("body", flag)?
        Ok(true)""",
    ]:
        for consumer, error in consumers:
            verify_delivery(setup + "\n" + consumer, error)

    # Constructing Ok does not suppress side effects or nested failure edges.
    verify_delivery("""    val t = Ticket("held")
    val fallible: Result[Bool, List[Text]] = Err(["nested"])
    finish_ticket(take t, Ok(fallible?)?)""", "E_RESOURCE")
    verify_delivery("""    var ready: Result[Bool, List[Text]] = Ok(true)
    val held = Ticket("held")
    ignore Ok(change_status(inout ready))?
    finish_ticket(take held, ready?)""", "E_RESOURCE")

    # Tracking successes must not evict previously supported Err facts.
    many = "".join(f"        val item{i}: Result[Bool, List[Text]] = Ok(true)\n        ignore item{i}\n"
                   for i in range(16))
    src.write_text(factory + f"""    with Output("setup", flag):
{many}        val failed: Result[Ticket, List[Text]] = Err(["value"])
        return take failed
""")
    execute(cli, "check", src)

    for setup in [
        "    var ready = Some(true)\n    ignore clear_optional(inout ready)",
        "    var ready = Some(true)\n    ignore ready |> inout clear_optional",
        "    var ready = Some(true)\n    if flag:\n        defer:\n            ignore clear_optional(inout ready)",
        "    var ready = Some(true)\n    for bit in [flag, true]:\n        ignore clear_optional(inout ready)",
        """    val ready = do -> Option[Bool]:
        val missing: Option[Bool] = None
        ignore missing?
        Some(true)""",
    ]:
        for consumer, error in consumers:
            verify_delivery(setup + "\n" + consumer, error, option=True)

    verify_delivery("""    val held = Ticket("held")
    val missing: Option[Bool] = None
    finish_ticket(take held, Some(missing?)?)""", "E_RESOURCE", option=True)
    verify_delivery("""    val held = Ticket("held")
    val moved = Some(take held)?
    Ticket.close(take moved)
    Ticket.close(take held)""", "E_MOVE", option=True)

    # Knowing Some cannot discharge an obligation carried by the payload.
    wrapped = """    val first: Result[Bool, Bool] = Ok(true)
    val ready = Some(first)
    val payload = ready?"""
    verify_delivery(wrapped, "E_MUST_USE", option=True)
    verify_delivery(wrapped + "\n    ignore payload", option=True)

    # Propagation moves the whole binding, even on a deferred exit.
    for option in flags:
        kind = "Option[Ticket]" if option else "Result[Ticket, List[Text]]"
        tag = "Some" if option else "Ok"
        setup = f'    val wrapped: {kind} = {tag}(Ticket("child"))\n'
        unwrap = "    val owner = take wrapped?\n    handoff(take owner)"
        verify_delivery(setup + unwrap, option=option)
        verify_delivery(setup + unwrap.replace("take wrapped", "wrapped"), "E_COPY", option=option)
        verify_delivery(setup + unwrap + "\n" + unwrap.replace("owner", "second"), "E_MOVE", option=option)
        verify_delivery(setup + "    val owner = take wrapped?", "E_RESOURCE", option=option)
    verify_delivery("""    val wrapped = Some(Some(Ticket("child")))
    val owner = take wrapped??
    handoff(take owner)""", option=True)
    verify_delivery("""    val number = 7
    val owner = take number?""", "E_PROPAGATE", option=True)
    verify_delivery("""    val wrapped: Option[Bool] = None
    defer:
        ignore wrapped
    val owner = take wrapped?""", "E_MOVE", option=True)
    for mode in ("borrow", "inout"):
        src.write_text(prefix + f"""function trial({mode} wrapped: Option[Ticket]) -> Option[Bool]:
    val owner = take wrapped?
    handoff(take owner)
    return Some(true)
""")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        assert p.returncode == 1 and "error[E_MOVE]" in p.stderr, p

    # Consuming an unwrapped argument moves its noncopyable source before ?.
    for option in flags:
        kind = "Option[Ticket]" if option else "Result[Ticket, List[Text]]"
        tag = "Some" if option else "Ok"
        setup = f'    val wrapped: {kind} = {tag}(Ticket("child"))\n'
        send = "    handoff(take wrapped?)"
        verify_delivery(setup + send, option=option)
        verify_delivery(setup + send + "\n" + send, "E_MOVE", option=option)
        verify_delivery(setup + "    defer:\n        val late = take wrapped\n" + send, "E_MOVE", option=option)
        verify_delivery(setup + f"    val next: {kind} = {tag}(take wrapped?)\n" + send, "E_MOVE", option=option)
    verify_delivery("""    val wrapped = Some(Ticket("child"))
    val later: Option[Bool] = None
    finish_ticket(take wrapped?, later?)""", "E_RESOURCE", option=True)
    verify_delivery("""    val wrapped: Result[Ticket, List[Text]] = Ok(Ticket("child"))
    finish_ticket(take wrapped?, Err(["later"])?)""", "E_RESOURCE")
    verify_delivery("""    val wrapped: Option[Ticket] = None
    defer:
        val late = take wrapped
    handoff(take wrapped?)""", "E_MOVE", option=True)
    for mode, error in [("borrow", "E_MOVE"), ("inout", "E_MOVE"), ("take", "E_ACCESS")]:
        call = "handoff(take wrapped?)" if mode != "take" else "conflict(wrapped, take wrapped?)"
        src.write_text(prefix + f"""function conflict(borrow other: Option[Ticket], take owner: Ticket):
    handoff(take owner)

function trial({mode} wrapped: Option[Ticket]) -> Option[Bool]:
    {call}
    return Some(true)
""")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        assert p.returncode == 1 and f"error[{error}]" in p.stderr, p

    # Constructors take the binding itself, including copyable bindings.
    verify_delivery("""    val wrapped = Some(true)
    val next = Some(take wrapped?)
    ignore wrapped""", "E_MOVE", option=True)
    verify_delivery("""    val next = Some(take Some(true)?)""", "E_MOVE", option=True)

    # Struct bindings must preserve every outstanding obligation.
    delivery += definitions[definitions.index("struct Bundle["):definitions.index("function send_bundle(")]
    box = '    val box = Bundle(Some(Ticket("child")), Ticket("spare"))\n'
    unpack = "    val Bundle(pending, spare) = take box\n"
    cleanup = "    defer:\n        Ticket.close(take spare)\n"
    send = "    handoff(take pending?)"
    for body, error in [
        (unpack + cleanup + send, None),
        (unpack.replace("take box", "box") + cleanup + send, "E_COPY"),
        (unpack + send + "\n    Ticket.close(take spare)", "E_RESOURCE"),
        (unpack + cleanup + send + "\n    val again = take box", "E_MOVE"),
        (unpack.replace("spare", "_") + send, "E_RESOURCE"),
        (unpack.replace(", spare", ""), "E_PATTERN"),
        (unpack.replace("Bundle", "Envelope"), "E_PATTERN"),
        ("    handoff(take box.pending?)", "E_MOVE"),
        ("    handoff(take box.spare)", "E_MOVE"),
    ]:
        verify_delivery(box + body, error, option=True)
    verify_delivery('    val Ticket(name) = Ticket("bypass")', "E_RESOURCE", option=True)
    verify_delivery('    val Some(owner) = Some(Ticket("partial"))', "E_PATTERN", option=True)
    verify_delivery("""    val result: Result[Bool, Bool] = Ok(true)
    val Bundle(_, spare) = Bundle(result, Ticket("spare"))
    Ticket.close(take spare)""", "E_MUST_USE", option=True)

    (src.parent / "library.lsyn").write_text("""module library
public struct Pair:
    first: Int
    module second: Int = 0

public struct Visible:
    first: Int
    second: Int
""")
    src.write_text("""import library as lib
val lib.Visible(a, b) = lib.Visible(1, 2)
assert a + b == 3
""")
    execute(cli, "check", src)
    src.write_text("""import library as lib
val lib.Pair(a, _) = lib.Pair(1)
""")
    p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
    assert p.returncode == 1 and "error[E_VISIBILITY]" in p.stderr, p

    for fields, error in [
        ("spare = spare, pending = pending", None),
        ("pending, spare = spare", None),
        ("spare = spare, pending", "E_PATTERN"),
        ("pending, pending = spare", "E_PATTERN"),
        ("pending = pending, pending = spare", "E_PATTERN"),
        ("pending = pending", "E_PATTERN"),
        ("pending = pending, sprae = spare", "E_FIELD"),
        ("pending = pending, spare = _", "E_RESOURCE"),
    ]:
        binding = f"    val Bundle({fields}) = take box\n"
        verify_delivery(box + binding + ("" if error else cleanup + send), error, option=True)
    verify_delivery("""    val result: Result[Bool, Bool] = Ok(true)
    val Bundle(spare = spare, pending = _) = Bundle(result, Ticket("spare"))
    Ticket.close(take spare)""", "E_MUST_USE", option=True)
    for label, code in [("second", "E_VISIBILITY"), ("secnd", "E_FIELD")]:
        src.write_text(f"""import library as lib
val lib.Pair({label} = _, first = a) = lib.Pair(1)
""")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        assert p.returncode == 1 and f"error[{code}]" in p.stderr, p
        if code == "E_FIELD":
            assert "second" not in p.stderr, p

    # Cross every declaration order with every binding order for equal types.
    lines = []
    names = ("red", "green", "blue")
    for i, layout in enumerate(permutations(names)):
        lines.append(f"struct Color{i}:")
        lines.extend(f"    {field}: Int" for field in layout)
        for j, order in enumerate(permutations(names)):
            labels = ", ".join(f"{n} = {n}{i}_{j}" for n in order)
            values = ", ".join(str(names.index(n)) for n in layout)
            lines.append(f"val Color{i}({labels}) = Color{i}({values})")
            for value, name in enumerate(names):
                lines.append(f"assert {name}{i}_{j} == {value}")
    src.write_text("\n".join(lines) + "\n")
    execute(cli, "build", "-O2", src, app)
    for command in [(cli, "start", src), (cli, "start-jit", src), (app,)]:
        assert execute(*command) == []

    # Skipping fields must not bypass obligations or read private data.
    for fields, error in [
        ("pending = pending, *_", "E_RESOURCE"),
        ("spare = spare, *_", "E_RESOURCE"),
        ("*_", "E_RESOURCE"),
        ("*_, spare", "E_PATTERN"),
        ("pending, *_, *_", "E_PATTERN"),
        ("pending, spare, extra, *_", "E_PATTERN"),
        ("pending, pending = spare, *_", "E_PATTERN"),
    ]:
        verify_delivery(box + f"    val Bundle({fields}) = take box", error, option=True)
    verify_delivery('    val Ticket(*_) = Ticket("bypass")', "E_RESOURCE", option=True)
    verify_delivery('    val (a, *_) = (1, 2)', "E_PATTERN", option=True)
    verify_delivery("""    val result: Result[Bool, Bool] = Ok(true)
    val Bundle(spare = spare, *_) = Bundle(Some(result), Ticket("spare"))
    Ticket.close(take spare)""", "E_MUST_USE", option=True)
    verify_delivery("""    val outer = Envelope(Bundle(Some(Ticket("child")), Ticket("spare")))
    val Envelope(bundle = Bundle(spare = spare, *_)) = take outer
    Ticket.close(take spare)""", "E_RESOURCE", option=True)
    verify_delivery("""    val outer = Envelope(Bundle(Some(Ticket("child")), Ticket("spare")))
    val Envelope(*_) = take outer""", "E_RESOURCE", option=True)
    src.write_text("""import library as lib
val lib.Pair(first = visible, *_) = lib.Pair(9)
assert visible == 9
""")
    execute(cli, "start", src)
    src.write_text("""import library as lib
val lib.Pair(second = secret, *_) = lib.Pair(9)
""")
    p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
    assert p.returncode == 1 and "error[E_VISIBILITY]" in p.stderr, p

    # Matching only a sibling field must not count as handling an error.
    cases = """struct Summary:
    id: Int
    status: Result[Int, Bool]

enum Report:
    Complete(id: Int, status: Result[Int, Bool])
    Empty

"""
    for expression, pattern in [
        ("Summary(9, Err(false))", "Summary(id = value, *_)"),
        ("Some(Summary(9, Err(false)))", "Some(Summary(value, *_))"),
        ("Report.Complete(9, Err(false))", "Report.Complete(value, *_)"),
    ]:
        src.write_text(cases + f"""function read() -> Int:
    match {expression}:
        case {pattern}:
            return value
""")
        p = subprocess.run([cli, "check", src], capture_output=True, text=True, timeout=30)
        assert p.returncode == 1 and "error[E_MUST_USE]" in p.stderr, p
    src.write_text(cases + """function read() -> Int:
    match Summary(9, Err(false)):
        case Summary(status = Ok(value), *_):
            return value
        case Summary(status = Err(_), *_):
            return 0
assert read() == 0
""")
    execute(cli, "start", src)
