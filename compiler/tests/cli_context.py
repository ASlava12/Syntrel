"""One acquisition and one cleanup per successful managed scope."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, example = sys.argv[1:]
base = Path(example).read_text()
program = base + '''
function relay[T](take resource: T) -> T:
    return take resource

function process_trace(take trace: Trace[Text]) -> Text:
    return with val text = take trace:
        text

function run_transfer():
    var source = Trace("first", "a")
    val local = take source
    source = Trace("second", "b")
    var other = relay(take local)
    assert process_trace(take other) == "a"
    other = take source
    with val text = take other:
        assert text == "b"

run_transfer()

function transfer_number() -> Int:
    val x = 1
    return take x
assert transfer_number() == 1

function status() -> Result[Int, Text]:
    return Ok(5)
val source_result = status()
val moved_result = take source_result
match moved_result:
    case Ok(n):
        assert n == 5
    case Err(_):
        assert false

function acquire(ok: Bool) -> Result[Trace[Text], Text]:
    ignore stdout.write_line("acquire")
    if ok:
        return Ok(Trace("outer", "inner"))
    return Err("unavailable")

function fail() -> Result[Unit, Text]:
    return Err("stop")

function work(ok: Bool) -> Result[Unit, Text]:
    with val name = acquire(ok)?:
        with Trace(name, true):
            fail()?
    return Ok(())

function check(ok: Bool, expected: Text):
    match work(ok):
        case Err(reason):
            assert reason == expected
        case Ok(_):
            assert false

check(false, "unavailable")
check(true, "stop")
var n = 0
while n < 3:
    with val _ = Trace("loop", n):
        n += 1
        if n == 1:
            continue
        break
assert n == 2

struct Label:
    name: Text

extend Label:
    function provide(borrow self: Self) -> Text:
        return self.name

    function close(take self: Self) -> Unit:
        ignore stdout.write_line(self.name)

val label = "done"
with val label = Label(label):
    assert label == "done"

val x = 4
val answer = with val (x, y) = Trace("first", (x, 6)):
    defer:
        ignore stdout.write_line("defer")
    with val total = Trace("nested", x + y):
        if total > 5:
            total
        else:
            0
assert x == 4
assert answer == 10
ignore stdout.write_line("after")
var amount = 2
amount += with Trace("add", true):
    3
assert amount == 5

function chosen(early: Bool) -> Text:
    return with val choice = Trace("chosen", "ok"):
        if early:
            return "early"
        choice
assert chosen(true) == "early"
assert chosen(false) == "ok"
assert with val value = Trace("assertion", 42):
    value == 42

function attempt(ok: Bool) -> Result[Unit, Text]:
    val done: Bool = with val name = acquire(ok)?:
        defer:
            ignore stdout.write_line("stop")
        fail()?
        true
    assert false
    return Ok(())

match attempt(false):
    case Err(reason):
        assert reason == "unavailable"
    case Ok(_):
        assert false
match attempt(true):
    case Err(reason):
        assert reason == "stop"
    case Ok(_):
        assert false

val (a, b) = if true:
    with val value = Trace("pair", 5):
        (value, value + 1)
else:
    (0, 0)
assert a == 5
assert b == 6
var iteration = 0
while iteration < 3:
    val index = with val i = Trace("index", iteration):
        iteration += 1
        if i == 0:
            continue
        if i == 2:
            break
        i
    assert index == 1
assert iteration == 3

function outcome() -> Result[Int, Text]:
    return with val x = Trace("result", 9):
        Ok(x)
val value = with Trace("box", true):
    outcome()
match value:
    case Ok(n):
        assert n == 9
    case Err(_):
        assert false
var visible = "old"
val snapshot = with Trace("snapshot", true):
    defer:
        visible = "new"
    visible
assert snapshot == "old"
assert visible == "new"

function step(inout counter: Int) -> Int:
    counter += 1
    return counter - 1
var counter = 0
var numbers = [2, 4]
numbers[step(inout counter)] += with val delta = Trace("indexed", 7):
    assert counter == 1
    delta
assert counter == 1
assert numbers[0] == 9
assert numbers[1] == 4
'''
expected = """begin difference
leaving body
end difference
begin distance
end distance
begin handoff
end handoff
begin first
end first
begin second
end second
acquire
acquire
begin outer
begin inner
end inner
end outer
begin loop
end loop
begin loop
end loop
done
begin first
begin nested
end nested
defer
end first
after
begin add
end add
begin chosen
end chosen
begin chosen
end chosen
begin assertion
end assertion
acquire
acquire
begin outer
stop
end outer
begin pair
end pair
begin index
end index
begin index
end index
begin index
end index
begin box
begin result
end result
end box
begin snapshot
end snapshot
begin indexed
end indexed
"""
with tempfile.TemporaryDirectory() as work:
    source, app = Path(work)/"scope.lsyn", Path(work)/"app"
    source.write_text(program)
    for cmd in ([cli, "build", source, app], [cli, "start", source], [cli, "start-jit", source], [app]):
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=25)
        assert (r.returncode, r.stdout, r.stderr) == (0, "" if "build" in cmd else expected, ""), r
    for code, bad in [
        ("E_ACCESS", '''struct State:
    var count: Int

extend State:
    function provide(borrow self: Self) -> Int:
        return self.count
    function close(take self: Self) -> Unit:
        pass

function conflict():
    var current = State(1)
    current.count = with val n = take current:
        n + 1
'''),
        ("E_MOVE", '''function bad():
    val resource = Trace("used", true)
    with take resource:
        pass
    ignore resource'''),
        ("E_MOVE", '''function bad():
    val resource = Trace("twice", true)
    with take resource:
        pass
    with take resource:
        pass'''),
        ("E_MOVE", '''function bad(flag: Bool):
    val resource = Trace("path", true)
    if flag:
        with take resource:
            pass
    ignore resource'''),
        ("E_MOVE", '''function bad():
    val resource = Trace("loop", true)
    var i = 0
    while i < 2:
        with take resource:
            i += 1'''),
        ("E_MOVE", '''function bad(borrow source: Trace[Text]):
    with take source:
        pass'''),
        ("E_MOVE", '''function bad(inout source: Text) -> Text:
    return take source'''),
        ("E_MOVE", '''function bad() -> Text:
    val source = "input"
    defer:
        ignore source
    return take source'''),
        ("E_MOVE", '''function bad():
    val source = "input"
    val moved = take source
    ignore source'''),
        ("E_MOVE", '''function bad():
    val source = "input"
    var target = "before"
    target = take source
    ignore source'''),
        ("E_MUST_USE", '''function status() -> Result[Int, Text]:
    return Ok(1)
function bad():
    val source = status()
    val destination = take source'''),
        ("E_TYPE", '''function bad():
    val resource = Trace("copy", true)
    with resource:
        pass'''),
        ("E_EFFECT", '''struct Log:
    x: Text
extend Log:
    function provide(borrow self: Self) -> Text:
        return self.x
    function close(take self: Self) -> Unit:
        ignore stdout.write_line(self.x)
function f() -> Unit:
    effects []
    with Log("io"):
        pass
f()'''),
        ("E_MUST_USE", '''struct Status:
    x: Bool
extend Status:
    function provide(borrow self: Self) -> Result[Bool, Text]:
        return Ok(self.x)
    function close(take self: Self) -> Unit:
        pass
with Status(true):
    pass'''),
        ("E_MUST_USE", 'function status() -> Result[Bool, Text]:\n    return Ok(true)\nval unused = with Trace("lost", true):\n    status()'),
        ("E_MATCH", 'val result = with Trace("missing", true):\n    pass'),
        ("E_NAME", 'val result = with val x = Trace("duplicate", true):\n    val x = false\n    x'),
        ("E_NAME", 'val result = with val x = Trace("local", true):\n    x\nassert x'),
        ("E_TYPE", 'val result: Bool = with Trace("type", true):\n    "wrong"'),
        ("E_TYPE", 'with val (x, y) = Trace("shape", true):\n    pass'),
        ("E_MUTABILITY", 'with val x = Trace("immutable", true):\n    x = false'),
        ("E_INTERFACE", 'struct Empty:\n    x: Bool\nwith Empty(true):\n    pass'),
        ("E_INTERFACE", '''struct Bad:
    x: Bool

extend Bad:
    function provide(borrow self: Self) -> Bool:
        return self.x

    function close(take self: Self) -> Result[Unit, Text]:
        return Err("failure")

with Bad(true):
    pass'''),
    ]:
        source.write_text(base + "\n" + bad + "\n")
        r = subprocess.run([cli, "start", source], capture_output=True, text=True, timeout=10)
        assert r.returncode and code in r.stderr and not r.stdout, r
