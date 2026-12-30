string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(tmp "${BUILD_ROOT}/syntrel-script-${id}")
file(MAKE_DIRECTORY "${tmp}")
function(fail message)
    file(REMOVE_RECURSE "${tmp}")
    message(FATAL_ERROR "${message}")
endfunction()
function(run expected expected_out expected_err)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "${expected}" OR NOT out STREQUAL "${expected_out}" OR NOT err MATCHES "${expected_err}")
        fail("Expected ${expected}; command ${ARGN}: got ${status}\n${out}\n${err}")
    endif()
endfunction()
# Inferring the type of the fallback must not execute it.
file(WRITE "${tmp}/sibling.lsyn" [=[
function observed() -> Option[Int]:
    effects [io]
    ignore console.write_line("fallback")
    return Some(42)
function same_choice[T](value: T, fallback: T) -> Bool:
    return value == fallback
function infer_choice() -> Bool:
    effects [io]
    val make = x => same_choice(x, observed())
    return make(None)
assert infer_choice() == false
]=])
foreach(mode start start-jit)
    run(0 "fallback\n" "^$" "${CLI}" "${mode}" "${tmp}/sibling.lsyn")
endforeach()
run(0 "" "^$" "${CLI}" build "${tmp}/sibling.lsyn" "${tmp}/sibling")
run(0 "fallback\n" "^$" "${tmp}/sibling")

# Inferring the return type of a closure must not execute it.
file(WRITE "${tmp}/local_callee.lsyn" [=[
function observed() -> Option[Int]:
    effects [io]
    ignore console.write_line("fallback")
    return Some(42)
function same_choice[T](value: T, fallback: T) -> Bool:
    return value == fallback
function infer_choice() -> Bool:
    effects [io]
    val fallback = () => observed()
    val make = x => same_choice(x, fallback())
    return make(None)
assert infer_choice() == false
]=])
foreach(mode start start-jit)
    run(0 "fallback\n" "^$" "${CLI}" "${mode}" "${tmp}/local_callee.lsyn")
endforeach()
run(0 "" "^$" "${CLI}" build "${tmp}/local_callee.lsyn" "${tmp}/local_callee")
run(0 "fallback\n" "^$" "${tmp}/local_callee")

# The later typed argument fixes the width before the earlier literal defaults.
file(WRITE "${tmp}/sibling_range.lsyn" [=[
function same[T](a: T, b: T, c: T) -> Bool:
    return a == b and a == c
function answer() -> Bool:
    val fallback: Option[UInt[8]] = Some(42)
    val make = x => same(x, Some(300), fallback)
    return make(None)
]=])
run(1 "" "E_LITERAL.*UInt\\[8\\]" "${CLI}" check "${tmp}/sibling_range.lsyn")

string(ASCII 255 invalid)
set(out "${tmp}/script")
foreach(mode start start-jit)
    run(0 "Hello, world!\n" "^$" "${CLI}" "${mode}" "${SCRIPT}" "${invalid}")
endforeach()
run(0 "" "^$" "${CLI}" build "${SCRIPT}" "${out}")
run(0 "Hello, world!\n" "^$" "${out}" "${invalid}")
set(src "${tmp}/root.lsyn")
file(WRITE "${src}" [=[
val inc = x => x + 1
stdout.write_line(f"{inc(41)}")?
]=])
foreach(mode start start-jit)
    run(0 "42\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "42\n" "^$" "${out}")

file(WRITE "${src}" [=[
val inc = x => x + 1
for i in range(40, 42):
    if i == 41:
        stdout.write_line(f"{inc(i)}")?
]=])
foreach(mode start start-jit)
    run(0 "42\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "42\n" "^$" "${out}")

file(WRITE "${src}" [=[
from std import list

val inc = x => x + 1
val numbers = list.map([40, 41], inc)
stdout.write_line(f"{numbers[0]} {numbers[1]}")?
]=])
foreach(mode start start-jit)
    run(0 "41 42\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "41 42\n" "^$" "${out}")

file(WRITE "${src}" [=[
from std import iter, list

val inc = x => x + 1
val numbers = list.collect(iter.map(range(4), inc))
val add = (a, b) => a + b
val total = iter.fold(numbers, 0, add)
stdout.write_line(f"{numbers[0]} {numbers[3]} {total}")?
]=])
foreach(mode start start-jit)
    run(0 "1 4 10\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "1 4 10\n" "^$" "${out}")

file(WRITE "${src}" [=[
from std import iter, list

val even = x => x % 2 == 0
val inc = x => x + 1
val numbers = list.collect(iter.map(iter.filter(range(4), even), inc))
val step = x => x + 1
val keep = x => x % 2 == 0
val piped = 4 |> range |> iter.filter(it, keep) |> iter.map(it, step) |> list.collect
assert piped == numbers
function ordered() -> List[Int]:
    val positive = x => x > 0
    return list.sorted(list.filter([], positive))

function pipeline() -> List[Int]:
    val positive = x => x > 0
    return [] |> list.filter(it, positive) |> list.sorted

assert ordered() == []
assert pipeline() == ordered()
function grouped() -> List[(Bool, List[Int])]:
    val positive = x => x > 0
    return [(true, list.sorted(list.filter([], positive)))]
assert grouped() == [(true, [])]
val next_item = x => x + 1
val operations: Array[(Int) -> Int effects [], 1] = Array(next_item)
val operation = operations[0]
assert operation(41) == 42
function index(inout calls: Int) -> Int:
    calls += 1
    return 0

function groups() -> (List[List[Int]], Int):
    var calls = 0
    var items: List[List[Int]] = [[]]
    val positive = x => x > 0
    items[index(inout calls)] = list.filter([], positive)
    return (items, calls)
assert groups() == ([[]], 1)
function matched(flag: Bool) -> (List[Int], Int):
    var calls = 0
    var data: List[List[Int]] = [[1]]
    val positive = x => x > 0
    data[index(inout calls)] = match flag:
        case val data if data:
            list.filter([], positive)
        case _:
            [2]
    return (data[0], calls)
assert matched(true) == ([], 1)
assert matched(false) == ([2], 1)
function positives(flag: Bool) -> List[Int]:
    val positive = x => x > 0
    val items = match flag:
        case true:
            list.filter([], positive)
        case false:
            [42]
    return items
assert positives(true) == []
assert positives(false) == [42]
val positive_item = x => x > 0
val rows = [list.filter([], positive_item), [42]]
assert rows == [[], [42]]
val negative_item = x => x < 0
val fixed_rows = Array([42], list.filter([], negative_item))
assert fixed_rows[0] == [42]
assert fixed_rows[1] == []
function wrap_item[T](value: T) -> List[T]:
    return [value]
function selected_rows(flag: Bool) -> List[Int]:
    val test = x => x > 0
    val values = match flag:
        case true:
            list.filter([], test)
        case false:
            42 |> wrap_item
    return values
assert selected_rows(true) == []
assert selected_rows(false) == [42]
val keep_item = x => x > 0
val wrapped_rows = Array(list.filter([], keep_item), wrap_item(42))
assert wrapped_rows[0] == []
assert wrapped_rows[1] == [42]
val include = x => x > 0
val fallback_items = wrap_item(42)
val more_items = [list.filter([], include), fallback_items]
assert more_items == [[], [42]]
function keep_function[T](f: (T) -> T effects []) -> (T) -> T effects []:
    return f
function next_value() -> (Int) -> Int effects []:
    val add = x => x + 1
    return keep_function(add)
val advance = next_value()
assert advance(numbers[0]) == 2
stdout.write_line(f"{numbers[0]} {numbers[1]}")?
]=])
foreach(mode start start-jit)
    run(0 "1 3\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "1 3\n" "^$" "${out}")

# File compilation accepts long call chains. Contextual hints follow the
# indexed expressions without imposing a second delimiter limit.
string(REPEAT "identity(" 300 opens)
string(REPEAT ")" 300 closes)
file(WRITE "${src}" "from std import list\nfunction identity[T](value: T) -> T:\n    return value\nfunction positives() -> List[Int]:\n    val positive = x => x > 0\n    return ${opens}list.filter([], positive)${closes}\n")
run(0 "[]\n" "^$" "${CLI}" run "${src}" positives)

# Infer from a deeply nested sibling initializer.
file(APPEND "${src}" "function sibling() -> List[List[Int]]:\n    val keep = x => x > 0\n    val other = ${opens}[42]${closes}\n    val rows = [list.filter([], keep), other]\n    return rows\n")
run(0 "[[], [42]]\n" "^$" "${CLI}" run "${src}" sibling)

# Direct lambda arguments use the same iterative producer walk.
file(APPEND "${src}" "function nested_input() -> List[Int]:\n    val id = x => x\n    return id(${opens}list.sorted([42, 1])${closes})\n")
foreach(mode run jit)
    run(0 "[1, 42]\n" "^$" "${CLI}" "${mode}" "${src}" nested_input)
endforeach()

# A later alias is still a callable even after querying its result.
file(APPEND "${src}" [=[
function composed() -> Int:
    val inc = x => x + 1
    val double = n => n * 2
    val alias = inc
    val value = 20 |> alias |> double
    assert double(inc(20)) == value
    return value
]=])
foreach(mode run jit)
    run(0 "42\n" "^$" "${CLI}" "${mode}" "${src}" composed)
endforeach()

# Check the producer once and emit its captures at the original statement.
file(APPEND "${src}" [=[
function reversed() -> Int:
    var offset = 1
    val double = n => n * 2
    val inc = x => x + offset
    offset = 3
    return 20 |> inc |> double
]=])
foreach(mode run jit)
    run(0 "42\n" "^$" "${CLI}" "${mode}" "${src}" reversed)
endforeach()

# The intervening initializer runs once, before the capture and mutation.
file(APPEND "${src}" [=[
function next_offset(inout calls: Int) -> Int:
    calls += 1
    return calls
function intervening() -> (Int, Int):
    var calls = 0
    val double = n => n * 2
    var offset = next_offset(inout calls)
    val inc = x => x + offset + offset
    offset = 10
    return (double(inc(19)), calls)
]=])
foreach(mode run jit)
    run(0 "(42, 1)\n" "^$" "${CLI}" "${mode}" "${src}" intervening)
endforeach()

# A write changes the captured value, including through an index.
file(APPEND "${src}" [=[
function writes() -> (Int, Int):
    var calls = 0
    val double = n => n * 2
    var offsets = Array(0, 0)
    offsets[1] += next_offset(inout calls)
    val inc = x => x + offsets[1]
    offsets[1] = 9
    return (double(inc(20)), calls)
]=])
foreach(mode run jit)
    run(0 "(42, 1)\n" "^$" "${CLI}" "${mode}" "${src}" writes)
endforeach()

# Match subject and branch values have different types. Only one arm runs.
file(APPEND "${src}" [=[
function selected_offset(flag: Bool) -> (Int, Int):
    var calls = 0
    val double = n => n * 2
    val offset = match flag:
        case true:
            next_offset(inout calls)
        case false:
            2
    val inc = x => x + offset
    return (double(inc(20)), calls)
function selected_both() -> ((Int, Int), (Int, Int)):
    return (selected_offset(true), selected_offset(false))
]=])
foreach(mode run jit)
    run(0 "((42, 1), (44, 0))\n" "^$" "${CLI}" "${mode}" "${src}" selected_both)
endforeach()

# Two different positions from the same declaration, in reverse capture order.
file(APPEND "${src}" [=[
function adjustments(inout calls: Int) -> (Int, (Bool, Int)):
    calls += 1
    return (3, (true, 2))
function tuple_input() -> (Int, Int):
    var calls = 0
    val double = n => n * 2
    val (delta, (_, shift)) = adjustments(inout calls)
    val adjust = x => x - shift + delta
    return (double(adjust(20)), calls)
]=])
foreach(mode run jit)
    run(0 "(42, 1)\n" "^$" "${CLI}" "${mode}" "${src}" tuple_input)
endforeach()

# Named projections follow field labels, even when captures use a different order.
file(APPEND "${src}" [=[
struct Adjustment:
    delta: Int
    unused: Bool
    pair: (Text, Int)
function make_adjustment(inout calls: Int) -> Adjustment:
    calls += 1
    return Adjustment(3, false, ("ok", 2))
function projected() -> ((Text, Int), Int):
    var calls = 0
    val id = n => n
    val Adjustment(pair = (name, shift), delta = offset, *_) = make_adjustment(inout calls)
    val adjust = x => (name, x - shift + offset)
    return (id(adjust(41)), calls)
]=])
foreach(mode run jit)
    run(0 "((\"ok\", 42), 1)\n" "^$" "${CLI}" "${mode}" "${src}" projected)
endforeach()

# Infer through two generic constructors, a default and a callback field.
file(APPEND "${src}" [=[
struct Box[T]:
    value: T
struct Shift[T]:
    delta: T
    extra: T = delta
function tick(inout count: Int) -> Int:
    count += 1
    return 1
function once() -> (Int, Int):
    var count = 0
    val double = n => n * 2
    val Box(Shift(extra = b, delta = a)) = Box(Shift(tick(inout count)))
    val adjust = x => x + a + b
    return (double(adjust(19)), count)
struct Apply[T]:
    op: (T) -> T effects []
    seed: T
function answer() -> Int:
    val inc = x => x + 1
    val Apply(run, value) = Apply(seed = 41, op = inc)
    return run(value)
]=])
foreach(mode run jit)
    run(0 "(42, 1)\n" "^$" "${CLI}" "${mode}" "${src}" once)
    run(0 "42\n" "^$" "${CLI}" "${mode}" "${src}" answer)
endforeach()

# Payload and callback types flow through generic variants.
file(APPEND "${src}" [=[
enum Reading[T]:
    Sample(value: T)
    Empty
    Pair(left: T, right: T)
enum TaskData[T]:
    Execute(op: (T) -> T effects [], seed: T)
function sample_id() -> Reading[Int]:
    val id = x => x
    return id(Sample(42))
function shadow_variant() -> Int:
    val id = x => x
    val Sample = x => x + 1
    return id(Sample(41))
function captured_variant() -> (Reading[Int], Int):
    var count = 0
    val id = x => x
    val event = Sample(tick(inout count))
    val capture = y => event
    return (id(capture(0)), count)
function run_variant() -> Int:
    val inc = x => x + 1
    val work = Execute(seed = 41, op = inc)
    return match work:
        case Execute(run, value):
            run(value)
]=])
foreach(mode run jit)
    run(0 "42\n" "^$" "${CLI}" "${mode}" "${src}" shadow_variant)
    run(0 "(root::Reading[Int].Sample(value = 1), 1)\n" "^$" "${CLI}" "${mode}" "${src}" captured_variant)
    run(0 "root::Reading[Int].Sample(value = 42)\n" "^$" "${CLI}" "${mode}" "${src}" sample_id)
    run(0 "42\n" "^$" "${CLI}" "${mode}" "${src}" run_variant)
endforeach()

# Expected result reaches the returned parameter, including a non-first pipe input.
file(APPEND "${src}" [=[
function ok() -> Result[Int, Bool]:
    val id = x => x
    return id(Ok(42))
function error_path() -> Result[Int, Bool]:
    val second = (a, b) => b
    return Err(false) |> second("unused", it)
function advance(inout calls: Int) -> Int:
    calls += 1
    return calls
function ordered_variant() -> (Option[Int], Int):
    var calls = 0
    val second = (a, b) => b
    val item: Option[Int] = Some(advance(inout calls)) |> second(advance(inout calls), it)
    return (item, calls)
]=])
foreach(mode run jit)
    run(0 "Result[Int, Bool].Ok(value = 42)\n" "^$" "${CLI}" "${mode}" "${src}" ok)
    run(0 "Result[Int, Bool].Err(error = false)\n" "^$" "${CLI}" "${mode}" "${src}" error_path)
    run(0 "(Option[Int].Some(value = 1), 2)\n" "^$" "${CLI}" "${mode}" "${src}" ordered_variant)
endforeach()

# Reordered tuple leaves and named fields determine different types of None.
file(APPEND "${src}" [=[
function swapped() -> (Option[Int], Option[Bool]):
    val pair = (a, b) => (b, a)
    return pair(None, None)
function deep() -> (Option[Int], (Bool, Option[Text])):
    val pack = (a, b) => (b, (true, a))
    val copy = pack
    val saved = None |> copy(it, None)
    return saved
function duplicate() -> (Option[Int], Option[Int]):
    val twice = x => (x, x)
    return twice(None)
function fields() -> record(a: Option[Int], z: (Option[Bool], Int)):
    val pair = (a, b) => record(z = (b, 42), a = a)
    return pair(None, None)
]=])
foreach(mode run jit)
    run(0 "(Option[Int].None, (true, Option[Text].None))\n" "^$" "${CLI}" "${mode}" "${src}" deep)
    run(0 "record(a = Option[Int].None, z = (Option[Bool].None, 42))\n" "^$" "${CLI}" "${mode}" "${src}" fields)
endforeach()

# List and array element types flow through a returned collection.
file(APPEND "${src}" [=[
function wrap[T](x: T) -> T:
    return x
function listed() -> List[Option[Int]]:
    val collect = (a, b) => [b, a]
    return wrap(collect(None, Some(42)))
function fixed() -> Array[Option[Bool], 2]:
    val collect = (a, b) => Array(b, a)
    return collect(None, Some(true))
]=])
foreach(mode run jit)
    run(0 "[Option[Int].Some(value = 42), Option[Int].None]\n" "^$" "${CLI}" "${mode}" "${src}" listed)
    run(0 "Array[Option[Bool], 2](Option[Bool].Some(value = true), Option[Bool].None)\n" "^$" "${CLI}" "${mode}" "${src}" fixed)
endforeach()

# Carry the result through the constructor body and the payload argument.
file(APPEND "${src}" [=[
function inferred_ok() -> Result[Option[Bool], Int]:
    val build = x => Ok(x)
    val alias = build
    val result = None |> alias
    return result
function inferred_nested() -> Option[Option[Int]]:
    val wrap = x => Some(x)
    return wrap(None)
]=])
foreach(mode run jit)
    run(0 "Result[Option[Bool], Int].Ok(value = Option[Bool].None)\n" "^$" "${CLI}" "${mode}" "${src}" inferred_ok)
    run(0 "Option[Option[Int]].Some(value = Option[Int].None)\n" "^$" "${CLI}" "${mode}" "${src}" inferred_nested)
endforeach()

file(APPEND "${src}" [=[
function inferred_checked() -> Result[Box[Option[Int]], ConstructionError]:
    val make = x => Box.try_create(x)
    return make(None)
]=])
foreach(mode run jit)
    run(0 "Result[root::Box[Option[Int]], ConstructionError].Ok(value = root::Box[Option[Int]](value = Option[Int].None))\n" "^$" "${CLI}" "${mode}" "${src}" inferred_checked)
endforeach()

# Inferring an input through a function must preserve its runtime precondition.
file(APPEND "${src}" [=[
function guarded_wrap[T](value: T, allowed: Bool) -> Option[T]:
    requires allowed
    return Some(value)
function guarded_inference(allowed: Bool) -> Option[Option[Int]]:
    val build = x => guarded_wrap(x, allowed)
    return build(None)
]=])
foreach(mode run jit)
    run(0 "Option[Option[Int]].Some(value = Option[Int].None)\n" "^$" "${CLI}" "${mode}" "${src}" guarded_inference true)
    run(1 "" "E_PRECONDITION" "${CLI}" "${mode}" "${src}" guarded_inference false)
endforeach()

# Callback aliases retain the original lambda across later result hints.
file(APPEND "${src}" [=[
function aliases() -> List[List[Int]]:
    val positive = x => x > 0
    val predicate = positive
    val again = predicate
    val selected = [] |> list.filter(it, again)
    val rows = [selected, [42]]
    val above = v => v > 0
    val test = above
    assert list.filter([-1, 0, +1], test) == [1]
    return rows
]=])
foreach(mode run jit)
    run(0 "[[], [42]]\n" "^$" "${CLI}" "${mode}" "${src}" aliases)
endforeach()

# Carry context back across generic consumers, even without a return annotation.
file(APPEND "${src}" "function backward():\n    val keep = x => x > 0\n    val first = list.filter([], keep)\n    val other = ${opens}first${closes}\n    val rows = [other, [42]]\n    assert rows == [[], [42]]\n")
run(0 "()\n" "^$" "${CLI}" run "${src}" backward)

# Cover independent expected types and converging uses of one result.
file(WRITE "${src}" [=[
from std import list

function use(items: List[Int]) -> List[Int]:
    return items

function named():
    val keep = x => x > 0
    val items = list.filter([], keep)
    val rows = use(items = items)
    assert rows == []

function writes():
    var rows: List[List[Int]] = [[1]]
    val keep = x => x > 0
    val items = list.filter([], keep)
    rows[0] = items
    assert rows == [[]]

function annotation():
    val keep = x => x > 0
    val items = list.filter([], keep)
    val copy: List[Int] = items
    assert copy == []

function diamond():
    val keep = x => x > 0
    val items = list.filter([], keep)
    val a = [items]
    val b = [items, items]
    val c = [a, b]
    val d: List[List[List[Int]]] = c
    assert d == [[[]], [[], []]]

function two():
    val positive = x => x > 0
    val yes = x => x
    val nums = list.filter([], positive)
    val flags = list.filter([], yes)
    val pair = (nums, flags)
    val typed: (List[Int], List[Bool]) = pair
    assert typed == ([], [])
]=])
foreach(entry named writes annotation diamond two)
    run(0 "()\n" "^$" "${CLI}" run "${src}" "${entry}")
    run(0 "()\n" "^$" "${CLI}" jit "${src}" "${entry}")
endforeach()

file(WRITE "${src}" [=[
defer:
    ignore console.write_line("cleanup")
ignore console.write_line("before")
function failed() -> Result[Int, Bool]:
    return Err(true)
val number = failed()?
assert false
function ordinary() -> Int:
    return 42
]=])
foreach(mode start start-jit)
    run(1 "before\ncleanup\n" "E_ENTRY_ERR.*Bool" "${CLI}" "${mode}" "${src}")
endforeach()
foreach(mode run jit)
    run(0 "42\n" "^$" "${CLI}" "${mode}" "${src}" ordinary)
    run(1 "" "E_FUNCTION.*root script" "${CLI}" "${mode}" "${src}" "<script>")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(1 "before\ncleanup\n" "E_ENTRY_ERR.*Bool" "${out}")
file(WRITE "${src}" "pass\n")
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "" "^$" "${out}")

run(0 "Count: 3, sum: 17\n" "^$" "${CLI}" start "${FORMATTED}")
run(0 "Count: 3, sum: 17\n" "^$" "${CLI}" start-jit "${FORMATTED}")
run(0 "" "^$" "${CLI}" build "${FORMATTED}" "${out}")
run(0 "Count: 3, sum: 17\n" "^$" "${out}")

# Only the tag is displayed, even for generic variants and file errors.
file(WRITE "${src}" [=[
enum Event[T]:
    Idle
    Received(secret: T)

function next() -> Event[Text]:
    effects [io]
    ignore console.write_line("once")
    return Event.Received("secret")

val idle: Event[Text] = Event.Idle
assert f"{idle}/{next()}" == "Idle/Received"
val status: Result[Int, Text] = Err("private")
assert f"{status}" == "Err"
assert match status:
    case Err(reason):
        reason == "private"
    case Ok(_):
        false

function name(borrow problem: FileError) -> Text:
    return f"{problem}"
assert name(FileError.Unavailable) == "Unavailable"
assert name(FileError.InvalidPath) == "InvalidPath"
assert name(FileError.NotFound) == "NotFound"
assert name(FileError.PermissionDenied) == "PermissionDenied"
assert name(FileError.NotRegular) == "NotRegular"
assert name(FileError.TooLarge) == "TooLarge"
assert name(FileError.InvalidUtf8(987)) == "InvalidUtf8"
assert name(FileError.IoFailure) == "IoFailure"
assert name(FileError.TimedOut) == "TimedOut"
assert name(FileError.NoSpace) == "NoSpace"
assert name(FileError.PublishedWithCleanupError) == "PublishedWithCleanupError"
]=])
foreach(mode start start-jit)
    run(0 "once\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "once\n" "^$" "${out}")
file(WRITE "${src}" [=[
val status: Result[Int, Text] = Err("private")
assert f"{status}" == "Err"
]=])
run(1 "" "E_MUST_USE" "${CLI}" check "${src}")

# The right operand supplies type information, never runtime evaluation order.
file(WRITE "${src}" [=[
function probe(label: Text) -> Text:
    effects [io]
    ignore console.write_line(label)
    return label

function outcome(value: Text) -> Result[Int, Text]:
    return Err(value)

function nested() -> Result[Result[Int, Text], Text]:
    return Ok(outcome("problem"))

function compare() -> Result[Bool, Text]:
    return Ok(Err("problem") == nested()?)

assert Err(probe("left")) != outcome(probe("right"))
val observed = outcome("private")
assert observed == Err("private")
assert observed != Ok(1)
assert outcome("a") != outcome("b")
assert compare() == Ok(true)
]=])
foreach(mode start start-jit)
    run(0 "left\nright\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "left\nright\n" "^$" "${out}")

# A helper can infer its console error or explicitly discard optional output.
file(WRITE "${src}" [=[
function report(line: Text) -> Result[Unit]:
    console.write_line(line)?
    return Ok(())

function optional_report(line: Text):
    ignore console.write_line(line)

report("required")?
optional_report("optional")
]=])
foreach(mode start start-jit)
    run(0 "required\noptional\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "required\noptional\n" "^$" "${out}")
file(WRITE "${src}" [=[
function unchecked(line: Text):
    console.write_line(line)
]=])
run(1 "" "E_MUST_USE" "${CLI}" check "${src}")

# The inner Bool error must not enter the script's ConsoleError set.
file(WRITE "${src}" [=[
function failed() -> Result[Int, Bool]:
    return Err(true)

val local = do -> Result[Int, Bool]:
    val n = failed()?
    Ok(n)
match local:
    case Err(true):
        console.write_line("handled")?
    case _:
        assert false
]=])
foreach(mode start start-jit)
    run(0 "handled\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "handled\n" "^$" "${out}")
# The inferred type set must not change the process diagnostic or drop
# ConsoleError's byte count. Exercise each member with the same shape.
foreach(failure missing console scalar ok)
    file(WRITE "${src}" "val mode = \"${failure}\"\n")
    file(APPEND "${src}" "val path = \"${tmp}/missing.txt\"\n" [=[
function output(fail: Bool) -> Result[Unit, ConsoleError]:
    if fail:
        return Err(ConsoleError.WriteFailed(37))
    return Ok(())

function custom(fail: Bool) -> Result[Unit, Text]:
    if fail:
        return Err("details")
    return Ok(())

defer:
    ignore stdout.write_line("cleanup")
custom(mode == "scalar")?
if mode == "missing":
    ignore files.read_text(path)?
output(mode == "console")?
stdout.write_line("done")?
]=])
    set(status 1)
    set(expected "cleanup\n")
    if(failure STREQUAL "missing")
        set(message "Err[(]FileError.NotFound[)]")
    elseif(failure STREQUAL "console")
        set(message "Err[(]ConsoleError.WriteFailed[(]written = 37[)][)]")
    elseif(failure STREQUAL "scalar")
        set(message "Err[(]Text[)]")
    else()
        set(status 0)
        set(expected "done\ncleanup\n")
        set(message "^$")
    endif()
    foreach(mode start start-jit)
        run("${status}" "${expected}" "${message}" "${CLI}" "${mode}" "${src}")
    endforeach()
    run(0 "" "^$" "${CLI}" build "${src}" "${out}")
    run("${status}" "${expected}" "${message}" "${out}")
endforeach()
file(REMOVE_RECURSE "${tmp}")
