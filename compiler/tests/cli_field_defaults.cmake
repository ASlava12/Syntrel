string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/field-defaults-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 20)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
file(WRITE "${dir}/model.lsyn" [=[module model

function tag() -> Int:
    return 17

public function scaled(value: Int, by: Int = tag()) -> Int:
    return value * by

public struct RecordBox[T]:
    value: T
    module secret: Int = tag()

public enum Event[T]:
    Row(value: T)
    End

public struct Batch[T]:
    items: List[T] = []
    first: Option[T] = None
    label: Int = tag()

public struct Bucket[T, U]:
    left: List[T] = []
    right: List[U] = []
    module code: Int = tag()

public struct Interval:
    start: Int = 0
    stop: Int
    invariant start <= stop
]=])
file(WRITE "${dir}/probe.lsyn" [=[from model import Batch, Interval, scaled

function tag() -> Int:
    return 99

function unreachable() -> Int:
    assert false
    return 0

struct Counter:
    var count: Int = 0
    var sequence: Wrapping[UInt[8]] = 255
    minimum: Option[Int] = None
    invariant count >= 0

struct Rectangle:
    width: Int
    height: Int = width
    area: Int = width * height

struct Pair[T]:
    first: T
    second: T = first

struct Transform:
    base: Int = 3
    scale: (Int) -> Int effects [] = value => value * base
    value: Int = 2

struct Mixed:
    x: Int
    y: Int = tag()
    z: Int
    w: Int = unreachable()
    counter: Counter = Counter()

function next_value(inout cursor: Int) -> Int:
    cursor += 1
    return cursor

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    val callback: (Int) -> Int effects [] = scaled
    assert callback(2) == 34
    assert scaled(2) == 34
    assert scaled(2, 5) == 10
    var a = Counter()
    a.sequence += 1
    a.count += 2
    assert a.sequence == 0
    assert a.minimum == None
    val b = Counter(4)
    assert b.sequence == 255 and b.count == 4
    var cursor = 0
    val mixed = Mixed(z = next_value(inout cursor), x = next_value(inout cursor), w = 3)
    assert cursor == 2 and mixed.x == 2 and mixed.z == 1
    assert mixed.y == 99 and mixed.w == 3 and mixed.counter.count == 0

    val square = Rectangle(next_value(inout cursor))
    assert square.width == 3 and square.height == 3 and square.area == 9
    assert cursor == 3
    val rect = Rectangle(height = next_value(inout cursor), width = next_value(inout cursor))
    assert cursor == 5 and rect.area == 20
    val pair = Pair("twice")
    assert pair.second == pair.first
    val transform = Transform()
    assert transform.scale(4) == 12
    val empty: Batch[Text] = Batch()
    assert empty.first == None and empty.items.length() == 0
    assert empty.label == 17
    val inferred = Batch(first = Some(42))
    assert inferred.first == Some(42) and inferred.items.length() == 0
    match Batch::[Int].try_create(label = 1):
        case Ok(item):
            assert item.first == None and item.label == 1
        case Err(_):
            return Ok(ExitStatus(3))

    val valid = Interval(stop = 8)
    assert valid.start == 0 and valid.stop == 8
    match Interval.try_create(stop = -1):
        case Err(_):
            pass
        case Ok(_):
            return Ok(ExitStatus(4))
    return Ok(ExitStatus(0))
]=])
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" probe.lsyn)
endforeach()
run(0 "^$" "${CLI}" build probe.lsyn "${dir}/probe")
run(0 "^$" "${dir}/probe")
file(WRITE "${dir}/joint.lsyn" [=[from model import Bucket as Imported
struct Group[A, B]:
    first: List[A] = []
    second: List[B] = []
    size: UInt[64] = first.length() + second.length()
    valid: Bool = true
    invariant valid
function count(inout n: Int, x: Int) -> Int:
    n = n * 10 + x
    return x
function select_one[T](a: T, b: T) -> T:
    return a
function scenario(flag: Bool):
    var n = 0
    val groups = [Group(second = [count(inout n, 1)]), Group(), Group(first = [count(inout n, 2)])]
    assert n == 12
    assert groups[0].size == 1 and groups[1].size == 0 and groups[2].first == [2]
    val chosen = select_one(Group([], [3]), Group([true], []))
    assert chosen.second == [3]
    val item = if flag:
        Group.try_create(first = [count(inout n, 3)])
    else:
        Group.try_create(second = [false], valid = false)
    match item:
        case Ok(group):
            assert flag and n == 123 and group.size == 1
        case Err(_):
            assert not flag and n == 12
scenario(true)
scenario(false)

const GROUPS = [Group(first = [true, false]), Group(), Group(second = [1])]
assert GROUPS[0].size == 2 and GROUPS[1].size == 0 and GROUPS[2].size == 1
val values = [Imported(left = [true]), Imported(right = [1])]
assert values[1].right == [1]
val other = [Imported(left = [1]), Imported(right = [true])]
assert other[0].left == [1]
]=])
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" joint.lsyn)
endforeach()
run(0 "^$" "${CLI}" build joint.lsyn "${dir}/joint")
run(0 "^$" "${dir}/joint")
file(WRITE "${dir}/defaults.lsyn" [=[struct Tile[T]:
    value: T
extend[T] Tile[T]:
    function both(borrow self: Self, other: T = self.value) -> (T, T):
        return (self.value, other)
function stop() -> Int:
    assert false
    return 0
function check(value: Int = stop()) -> Int:
    return value
function mix(a: Int, b: Int, c: Int = 10 * a + b) -> Int:
    return c
function borrow_x(borrow value: Text = "ok") -> Text:
    return value
function take_x(take value: Text = "ok") -> Text:
    return value
function repeat[T](value: T, items: List[T] = [value]) -> List[T]:
    return items
function square(value: Int, by: Int = value) -> Int:
    return value * by
function measure(width: Int, height: Int = width, area: Int = width * height) -> Int:
    return area
function pair[T](first: T, second: T = first) -> (T, T):
    return (first, second)
struct Point:
    x: Int
extend Point:
    function scale(borrow self: Self, factor: Int = self.x) -> Int:
        return self.x * factor
function next(inout calls: Int) -> Int:
    calls += 1
    return calls
function add(inout total: Int, amount: Int = total):
    total += amount
@entry
function main():
    var calls = 0
    assert measure(next(inout calls)) == 1
    assert calls == 1
    assert measure(5) == 25
    assert measure(5, height = 3) == 15
    assert measure(5, area = 7) == 7
    assert pair(15) == (15, 15)
    assert pair("hi") == ("hi", "hi")
    assert Point(4).scale() == 16
    add(inout calls)
    assert calls == 2
    assert borrow_x() == "ok"
    assert take_x() == "ok"
    assert repeat(2) == [2]
    assert (4 |> square) == 16
    assert Tile(3).both() == (3, 3)
    calls = 0
    assert mix(b = next(inout calls), a = next(inout calls)) == 21
    assert calls == 2
    assert check(1) == 1
]=])
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" defaults.lsyn)
endforeach()
run(0 "^$" "${CLI}" build defaults.lsyn "${dir}/defaults")
run(0 "^$" "${dir}/defaults")
file(COPY "${CMAKE_CURRENT_LIST_DIR}/fixtures/pipe_defaults.lsyn" DESTINATION "${dir}")
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" pipe_defaults.lsyn)
endforeach()
run(0 "^$" "${CLI}" build pipe_defaults.lsyn "${dir}/pipe_defaults")
run(0 "^$" "${dir}/pipe_defaults")
file(COPY "${CMAKE_CURRENT_LIST_DIR}/fixtures/default_callbacks.lsyn" DESTINATION "${dir}")
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" default_callbacks.lsyn)
endforeach()
run(0 "^$" "${CLI}" build -O2 default_callbacks.lsyn "${dir}/callbacks")
run(0 "^$" "${dir}/callbacks")
file(COPY "${CMAKE_CURRENT_LIST_DIR}/fixtures/constructor_callbacks.lsyn" DESTINATION "${dir}")
file(WRITE "${dir}/imported_callbacks.lsyn" [=[import model
from std.list import map
val rows = map([1, 2, 3], model.RecordBox)
assert rows[0].value == 1
val make: (Text) -> model.RecordBox[Text] effects [] = model.RecordBox::[Text]
assert make("a").value == "a"
val row: (Int) -> model.Event[Int] effects [] = model.Event.Row
assert row(1) == model.Event.Row(1)
val events = map(["a", "b"], model.Event.Row)
assert events[1] == model.Event.Row("b")
val check: (Int, Int) -> Result[model.Interval, ConstructionError] effects [] = model.Interval.try_create
assert check(1, 2) == Ok(model.Interval(1, 2))
assert check(2, 1).is_err()
]=])
foreach(example constructor_callbacks imported_callbacks)
    foreach(mode start start-jit)
        run(0 "^$" "${CLI}" "${mode}" "${example}.lsyn")
    endforeach()
    run(0 "^$" "${CLI}" build -O2 "${example}.lsyn" "${dir}/make")
    run(0 "^$" "${dir}/make")
endforeach()
file(WRITE "${dir}/invalid_callback.lsyn" [=[from model import Interval
val make: (Int, Int) -> Interval effects [] = Interval
ignore make(3, 1)
]=])
foreach(mode start start-jit)
    run(1 "E_INVARIANT" "${CLI}" "${mode}" invalid_callback.lsyn)
endforeach()
run(0 "^$" "${CLI}" build -O2 invalid_callback.lsyn "${dir}/make")
run(1 "E_INVARIANT" "${dir}/make")
function(reject message body)
    file(WRITE "${dir}/reject.lsyn" "${body}\n")
    run(1 "${message}" "${CLI}" check reject.lsyn)
endfunction()
reject("E_COPY.*callback argument 1.*take" [=[@noncopyable
struct Key:
    id: Int
struct Holder:
    key: Key
val put: (borrow Key) -> Holder effects [] = Holder]=])
reject("E_VISIBILITY.*positional argument 2" [=[import model
val make: (Int, Int) -> model.RecordBox[Int] effects [] = model.RecordBox]=])
reject("E_VISIBILITY.*positional argument 2" [=[from model import RecordBox
val make: (Int, Int) -> Result[RecordBox[Int], ConstructionError] effects [] = RecordBox.try_create]=])
reject("E_ARGUMENT.*missing required field 'stop'" [=[from model import Interval
val make: (Int) -> Interval effects [] = Interval]=])
reject("E_INFER" [=[from model import RecordBox
from std.list import map
val values = map([], RecordBox)]=])
reject("E_MUST_USE" [=[from model import Interval
val make: (Int, Int) -> Result[Interval, ConstructionError] effects [] = Interval.try_create
val result = make(1, 2)]=])
reject("E_TYPE" [=[function needs(x: Int, y: Int, z: Int = 0) -> Int:
    return x + y + z
val f: (Int) -> Int effects [] = needs]=])
reject("E_TYPE" [=[function needs(inout x: Int, by: Int = 2):
    x += by
val f: (Int) -> Unit effects [mutate] = needs]=])
reject("E_EFFECT" [=[function impure(n: Int = 1) -> Int:
    return Shared(n).get()
val f: () -> Int effects [] = impure
ignore f()]=])
reject("E_TYPE" [=[function copy[T](x: T, by: T = x) -> T:
    return by
val f: (Text) -> Int effects [] = copy]=])
reject("E_LITERAL.*UInt" [=[function scale(x: UInt[8], factor: UInt[8] = 2) -> UInt[8]:
    return x * factor
function bad() -> UInt[8]:
    return 256 |> scale]=])
reject("E_TYPE" [=[function scale(x: UInt[8], factor: UInt[8] = 2) -> UInt[8]:
    return x * factor
function bad(n: Int) -> UInt[8]:
    return n |> scale]=])
reject("E_ARGUMENT.*required parameter follows" [=[function bad(x: Int = 1, y: Int):
    pass]=])
reject("E_ARGUMENT.*inout" [=[function bad(inout x: Int = 1):
    pass]=])
reject("E_NAME.*before initialization" [=[function bad(x: Int = y, y: Int = 1):
    pass]=])
reject("E_NAME.*before initialization" [=[function bad(x: Int = x):
    pass]=])
reject("E_EFFECT" [=[function bad(x: Result[Text, FileError] = files.read_text("bad")):
    ignore x]=])
reject("E_ENTRY" [=[@entry
function main(args: List[Text] = []):
    pass]=])
reject("E_CONTRACT" [=[function bad(x: Int = get()?):
    pass]=])
reject("E_ARGUMENT.*missing required parameter" [=[function add(a: Int, b: Int = 1) -> Int:
    return a + b
function bad() -> Int:
    return add(b = 2)]=])
reject("E_ARGUMENT.*missing required field 'stop'" [=[from model import Interval
function bad() -> Interval:
    return Interval(1)]=])
reject("E_ARGUMENT.*supplied twice" [=[from model import Interval
function bad() -> Interval:
    return Interval(1, start = 2)]=])
reject("E_EFFECT.*Bad.value" [=[struct Bad:
    value: Result[Text, FileError] = files.read_text("bad")]=])
reject("E_NAME" [=[struct Bad:
    value: Int = local
function bad(local: Int) -> Bad:
    return Bad()]=])
reject("E_NAME.*before initialization" [=[function later() -> Int:
    return 3
struct Bad:
    first: Int = later()
    later: Int = 0]=])
reject("E_NAME.*before initialization" [=[struct Bad:
    first: Int = first]=])
reject("E_LITERAL" [=[struct Bad:
    value: Wrapping[UInt[8]] = 256]=])
reject("E_INFER" [=[from model import Batch
function bad() -> Int:
    val unknown = Batch()
    return unknown.label]=])
reject("E_VISIBILITY.*code" [=[from model import Bucket
ignore [Bucket(left = [1]), Bucket(right = [true], code = 2)]]=])
reject("E_VISIBILITY.*code" [=[from model import Bucket
ignore [Bucket.try_create(left = [1]), Bucket.try_create(right = [true], code = 2)]]=])
reject("E_INFER" [=[from model import Bucket
ignore [Bucket(), Bucket(left = [true])]]=])
reject("E_ARGUMENT.*missing required field 'second'" [=[struct Required[A, B]:
    first: List[A]
    second: List[B]
ignore [Required([1]), Required([], [true])]]=])
reject("E_ARGUMENT.*supplied twice" [=[from model import Bucket
ignore [Bucket([1], left = [2]), Bucket(right = [true])]]=])
reject("E_MUST_USE" [=[from model import Bucket
val items = [Bucket.try_create(left = [1]), Bucket.try_create(right = [true])]]=])
file(REMOVE_RECURSE "${dir}")
