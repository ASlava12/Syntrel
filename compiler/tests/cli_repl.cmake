string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(input "${BUILD_ROOT}/syntrel-repl-${id}.txt")

function(repl source expected_status expected_out)
    file(WRITE "${input}" "${source}")
    execute_process(COMMAND "${CLI}" repl ${REPL_OPTION} INPUT_FILE "${input}"
        RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
    file(REMOVE "${input}")
    if(NOT status STREQUAL "${expected_status}" OR NOT out STREQUAL "${expected_out}")
        message(FATAL_ERROR "REPL got status ${status}, stdout [${out}], stderr [${err}]")
    endif()
    if(NOT ARGN AND NOT err STREQUAL "")
        message(FATAL_ERROR "Unexpected REPL stderr [${err}]")
    endif()
    foreach(diagnostic IN LISTS ARGN)
        if(NOT err MATCHES "${diagnostic}")
            message(FATAL_ERROR "Missing ${diagnostic} in REPL stderr [${err}]")
        endif()
    endforeach()
endfunction()

repl([=[var xs = [1, 2, 3]
var index = 0 as UInt[64]
var total = 0
for n from xs.get(index):
    index += 1
    total += n

total
]=] 0 "6\n")

repl([=[var kept: List[Int] = []
for case Some(n) in [None, Some(1), Some(3)] if n > 1:
    kept.append(n)

val picked = if case Some(n) = kept.get(0) if n < 5:
    n
else:
    0

picked
]=] 0 "3\n")

repl([=[var result = 0
for case Some(x) in [None, Some(2), Some(5)]:
    result += x

result
]=] 0 "7\n")

repl([=[var xs = [1, 2, 3]
var total = 0
while case [head, *_] = xs:
    total += head
    xs = xs[1:]

total
]=] 0 "6\n")

repl([=[val sample = Some(41)
if case Some(n) = sample:
    assert n == 41

val answer = if case Some(n) = sample:
    n + 1
else:
    0

answer
]=] 0 "42\n")

repl([=[function area(width: Int, height: Int = width, scale: Int = 1) -> Int:
    return width * height * scale

area(4)
area(4, 3)
area(4, scale = 2)
:help area
]=] 0 [=[16
12
32
function area(width: Int, height: Int = width, scale: Int = 1) -> Int:
]=])

repl([=[from std import iter, list
var offset = 2
val xs = iter.map(range(4), x => x ** 2 + offset)
offset = 10
list.collect(xs)
val ys = iter.filter(xs, x => x % 2 == 0)
list.collect(ys)
var f: (Int) -> Int effects [] = x => x + offset
val g: (Int) -> Int effects [] = x => f(x) * 2
f = x => x - offset
g(3)
f(3)
:mode jit
list.collect(ys)
:mode interpret
list.collect(xs)
]=] 0 [=[[2, 3, 6, 11]
[2, 6]
26
-7
[2, 6]
[2, 3, 6, 11]
]=])

repl([=[function make(offset: Int) -> (Int) -> Int effects []:
    return x => x + offset

val factory: (Int) -> ((Int) -> Int effects []) effects [] = make
val h = factory(7)
h(8)
var f: (Int) -> Int effects [] = n => n * 2
val fs = [f, h]
f = n => n - 4
fs[0](7)
fs[1](8)
if true:
    f = n => n + 4
    assert false, "rollback"

f(7)
]=] 1 "15\n14\n15\n3\n" "E_ASSERT.*rollback")

repl([=[function twins(n: Int) -> (Int, Int):
    val pair = with val group = tasks.scope(deterministic = true):
        val first = group.spawn(() => n * 2)
        val second = group.spawn(() => n * 4)
        (group.join(first), group.join(second))
    return pair

val run: (Int) -> (Int, Int) effects [suspend] = twins
run(3)
]=] 0 "(6, 12)\n")

# Replacing the sole owner should drop code and allow safe slot reuse.
repl([=[:mode interpret
var f: (Int) -> Int effects [] = x => x
f = x => x * 2
f = x => x + 3
f(4)
:stats
:reset
:stats
]=] 0 [=[7
jit=0 interpret=4 identity_fallbacks=0 peak_mapped_bytes=0 hits=0 cached_bytes=0 callable_modules=1
jit=0 interpret=0 identity_fallbacks=0 peak_mapped_bytes=0 hits=0 cached_bytes=0
]=])

# The old binding is in scope until the initializer succeeds. A replacement
# keeps the slot and mutability, including when its value changes type.
repl([=[val n = 4
var label = 5
:complete :replace la
:replace n = n + 1
n
:replace n = 7 // 0
n
:replace n = "oops" + 1
n
:replace label = "ready"
label = label + "!"
label
:replace n = "text"
n = "wrong"
:vars
n
]=] 1 [=[label
5
5
5
"ready!"
val n: Text
var label: Text
"text"
]=] "E_DIVIDE_ZERO.*<repl:6>:1:16" "E_TYPE" "immutable binding 'n'" "immutable binding declared here: <repl:13>:1:10")

repl([=[var offset = 2
val shift = (x: Int) => x + offset
offset = 10
:type shift
shift(3)
val fresh = (x: Int) => Shared(x).get()
:type fresh
fresh(42)
]=] 0 "(Int) -> Int effects []\n5\n(Int) -> Int effects [identity]\n42\n")

repl([=[var n = 41
val read = () => n + 1
n = 0
:type read
read()
val create = () => Shared(n).get()
:type create
create()
]=] 0 "() -> Int effects []\n42\n() -> Int effects [identity]\n0\n")

repl([=[val n = 3
val before: (Int) -> Int effects [] = x => x + n
:replace n = n * 2
before(5)
n
:replace before: (Int) -> Int effects [] = x => before(x) + n
before(5)
:replace n = "text"
before(5)
:replace before = 99
before
function identity[T](x: T) -> T:
    return x

:replace n = identity
n(3)
:replace n = n("hi")
n
:vars
]=] 0 "8\n6\n14\n14\n99\n3\n\"hi\"\nval n: Text\nval before: Int\n")

repl([=[val title = "hello"
:limits blob-live-bytes 7
:replace title = "world"
:limits blob-live-bytes off
var count = 3
function fail(inout n: Int) -> Result[Int, Text]:
    n += 1
    return Err("oops")

:replace title = fail(inout count)?
count
title
:replace title = fail(inout count)
count
title
:replace unknown = 1
:replace (count, title) = (4, "bad")
:replace count = 1 +
:replace
:vars
]=] 1 "3\n\"world\"\n3\n\"world\"\nval title: Text\nvar count: Int\n"
    "E_REPL_RESULT.*oops" "E_REPL_STATE" "unknown saved variable in :replace" "E_REPL_COMMAND.*expected :replace")

# A previous five-byte value and its five-byte replacement cannot both fit
# as live inputs. Literal text and comments must not count as reads of x.
repl([=[val x = "hello"
:limits blob-live-bytes 7
:replace x = "xxxxx"
:replace x = "world" # x
:replace x = f"xxx"
:limits blob-live-bytes off
x
:replace x = f"token={x}"
x
:replace x: () -> Text effects [] = () => x
x()
]=] 0 [=["xxx"
"token=xxx"
"token=xxx"
]=])

# The binding name occurs inside a longer identifier and in a byte literal.
repl([=[val x = b"hello"
val index = 5
:limits blob-live-bytes 7
:replace x = b"xxxxx"
:replace x = (index, b"abc")
:limits blob-live-bytes off
x
]=] 0 "(5, b\"abc\")\n")

# Only the receiver is a local. Keep real references beside a selector.
repl([=[struct Box:
    x: Int

val x = "hello"
val box = Box(5)
:limits blob-live-bytes 7
:replace x = (box.x, "abc")
:limits blob-live-bytes off
x
:replace x = box.x
:replace x = x + box.x
x
]=] 0 "(5, \"abc\")\n10\n")

# Bound lambda parameters are not reads of an old REPL value. Free
# occurrences before and after the lambda still refer to that value.
repl([=[val x = "hello"
:limits blob-live-bytes 7
:replace x = 1 |> (x => "abc")
:limits blob-live-bytes off
x
:replace x = "hello"
:limits blob-live-bytes 7
:replace x = 1 |> (x => 2 |> (x => "abc"))
:limits blob-live-bytes off
x
:replace x = 10
:replace x = (1 |> (x => x + 1)) + x
x
:replace x = x + (2 |> (x => x + 1))
x
:replace x = 2 |> (y => 1 |> (z => x + y + z))
x
:replace x = 2 |> (x => (1 |> (x => x + 1)) + x)
x
]=] 0 [=["abc"
"abc"
12
15
18
4
]=])

# Test ordinary evaluation, a parameter list and sibling lambdas.
repl([=[val x = "hello"
:limits blob-live-bytes 7
1 |> (x => 2 |> (x => x + 1) |> (z => "abc"))
:limits blob-live-bytes off
x
from std import iter
:replace x = iter.fold(range(3), 0, (x, y) => x + y)
x
:replace x = (1 |> (x => x)) + (2 |> (y => x + y))
x
]=] 0 [=["abc"
"hello"
3
6
]=])

# Only the final values count towards the retained snapshot. A failed
# replacement due to an unmentioned value keeps both original bindings.
repl([=[val title = "abc"
val other = "def"
:limits blob-live-bytes 7
:replace title = "1234"
:replace title = "12345"
:limits blob-live-bytes off
title
other
]=] 1 "\"1234\"\n\"def\"\n" "E_LIMIT.*REPL retained value budget exhausted")

# Replaying an import keeps the active alias. Mixed cells still install new names.
repl([=[from std import iter
import std.iter
from std import iter, list
import std.list as list
from std.iter import nth as get
from std.iter import nth as get
from std.iter import nth as find_at
get([1, 2], 0)
find_at([1, 2], 1)
list.collect(iter.limit(range(10), 2))
:complete it
]=] 0 [=[Option[Int].Some(value = 1)
Option[Int].Some(value = 2)
[0, 1]
iter
]=])

# The earlier alias has a larger column. Report the new cell as the conflict.
repl([=[from std import numbers as x
import std.list as x
from std.iter import nth as get
from std.iter import skip as get
from std import iter
from std import iter, iter
get([2], 0)
]=] 1 "Option[Int].Some(value = 2)\n"
    "here: <repl:2>:1:20" "first declaration: <repl:1>:1:28"
    "conflicting file-scope name 'get'" "here: <repl:6>:1:23")

repl([=[from std import iter, list, text
:complete iter.sk
:complete iter.ta
val lines = text.lines("# settings\n# local\nport=80\n# note\nworkers=4")
lines |> iter.skip_while(it, line => line.starts_with("#")) |> iter.nth(it, 0)
lines |> iter.take_while(it, line => line.starts_with("#")) |> list.collect
:help iter.skip
val rows = text.lines("day\nmon\ntue\nwed") |> iter.skip(it, 1)
list.collect_up_to(rows, 2)
list.collect(rows)
range(1000000000) |> iter.skip(it, count = 10) |> iter.limit(it, 2) |> list.collect
]=] 0 [=[skip
skip_while
take_while
Option[Text].Some(value = "port=80")
["# settings", "# local"]
function skip[S: Iterable[C], C: Iterator[T], T](source: S, count: UInt[64]) -> Skipped[S, C, T]:
Skip the first count items on demand. A shorter source yields no items.
["mon", "tue"]
["mon", "tue", "wed"]
[10, 11]
]=])

repl([=[from std import iter, list
:complete iter.ch
iter.chunks(range(5), 2) |> list.collect
:help iter.chain
val joined = iter.chain([1, 2], range(3, 6))
list.collect_up_to(joined, 3)
list.collect(joined)
]=] 0 [=[chain
chunks
[[0, 1], [2, 3], [4]]
function chain[L: Iterable[C], R: Iterable[D], C: Iterator[T], D: Iterator[T], T](left: L, right: R) -> Chained[L, R, C, D, T]:
Traverse left then right. Start the right cursor only when left ends.
[1, 2, 3]
[1, 2, 3, 4, 5]
]=])

repl([=[from std import iter, list
:complete iter.z
val rows = iter.zip(["a", "b"], range(1, 4))
list.collect(rows)
list.collect(rows)
list.collect(iter.zip_longest(["a", "b"], range(1)))
]=] 0 [=[zip
zip_longest
[("a", 1), ("b", 2)]
[("a", 1), ("b", 2)]
[(Option[Text].Some(value = "a"), Option[Int].Some(value = 0)), (Option[Text].Some(value = "b"), Option[Int].None)]
]=])

repl([=[from std import list, iter
:complete iter.cont
:complete iter.index
list.contains(["a", "b"], "b")
list.index_of(["a", "b", "b"], "b")
iter.index_of("🌳кот", 'к')
range(1000000000) |> iter.contains(it, 4)
]=] 0 [=[contains
index_of
true
Option[UInt[64]].Some(value = 1)
Option[UInt[64]].Some(value = 1)
true
]=])

repl([=[from std import iter, list
iter.flatten([[1, 2], [3]]) |> list.collect
iter.flat_map([2, 0, 3], n => range(n)) |> list.collect
]=] 0 [=[[1, 2, 3]
[0, 1, 0, 1, 2]
]=])

repl([=[from std import iter, numbers, text
:complete iter.f
:help iter.find_map
text.split("no,42,99", ",") |> iter.find_map(it, s => numbers.parse_int(s).ok())
:help iter.reduce
range(1000000000) |> iter.find(it, n => n > 3)
iter.reduce(range(0), (a, b) => a + b)
iter.fold(range(4), 0, (a, n) => a + n)
iter.try_fold(text.split("3,4", ","), 0, (a, x) => numbers.parse_int(x).map(n => n + a))
]=] 0 [=[filter
filter_map
find
find_map
flat_map
flatten
fold
function find_map[S: Iterable[C], C: Iterator[T], T, U](source: S, transform: (T) -> Option[U] effects []) -> Option[U]:
Return the first Some from transform without requesting another item.
Option[Int].Some(value = 42)
function reduce[S: Iterable[C], C: Iterator[T], T](source: S, combine: (T, T) -> T effects []) -> Option[T]:
Start with the first item and combine from left to right. An empty source returns None.
Option[Int].Some(value = 4)
Option[Int].None
6
Result[Int, std::numbers::IntParseError].Ok(value = 7)
]=])

repl([=[from std import iter, list
:help iter.filter_map
range(3) |> iter.filter_map(it, n => Some(n + 1)) |> list.collect
[Some(1), None, Some(3)] |> iter.filter_map(it, x => Some(x? + 1)) |> list.collect
:help list.filter_map
[Some(1), None, Some(3)] |> list.filter_map(it, x => Some(x? + 1))
:complete iter.li
:help iter.limit
range(8) |> iter.filter(it, n => n > 3) |> iter.map(it, n => n * n) |> list.collect
range(1000000000) |> iter.limit(it, count = 3) |> list.collect
]=] 0 [=[function filter_map[S: Iterable[C], C: Iterator[T], T, U](source: S, transform: (T) -> Option[U] effects []) -> FilterMapped[S, C, T, U]:
Transform on demand, skipping only None. Some(Err(error)) keeps the error.
[1, 2, 3]
[2, 4]
function filter_map[T, U, S: Iterable[C], C: Iterator[T]](values: S, transform: (T) -> Option[U] effects []) -> List[U]:
Transform each item once in traversal order. Collect Some values and skip None.
[2, 4]
limit
function limit[S: Iterable[C], C: Iterator[T], T](source: S, count: UInt[64]) -> Limited[S, C, T]:
Yield at most count items. A zero limit never starts the source.
[16, 25, 36, 49]
[0, 1, 2]
]=])

repl([=[from std import list, numbers, text
:help list.try_map
text.split("2,-3,5", ",") |> list.try_map(it, numbers.parse_int)
text.split("2,x,5", ",") |> list.try_map(it, numbers.parse_int)
]=] 0 [=[function try_map[T, U, E, S: Iterable[C], C: Iterator[T]](values: S, transform: (T) -> Result[U, E] effects []) -> Result[List[U], E]:
Transform an iterable in order. Return the first Err without requesting another item.
Result[List[Int], std::numbers::IntParseError].Ok(value = [2, -3, 5])
Result[List[Int], std::numbers::IntParseError].Err(error = std::numbers::IntParseError.InvalidSyntax)
]=])

repl([=[from std import list, text
:complete list.col
:complete range(2).
:help range(2).iter
:type list.collect(text.split("x", ","))
range(4) |> list.collect
range(1000000000) |> list.collect_up_to(it, count = 2)
]=] 0 [=[collect
collect_up_to
iter
next
Range[Int, UInt[1]].iter() returns this cursor at its current position.
List[Text]
[0, 1, 2, 3]
[0, 1]
]=])

repl([=[:help range
:type range(3)
:type range(4 as UInt[8])
val stop: UInt[64] = 5
stop |> range
stop |> range(it, step = 2)
range("abc")
range(3, step = false)
]=] 1 [=[range(stop) or range(stop, step = stride)
range(start, stop) or range(start, stop, step)
Lazy integer range. The start defaults to 0 and stop is excluded.
The step defaults to 1. Negative steps count down. A zero step is invalid.
Range[Int, UInt[1]]
Range[UInt[8], UInt[1]]
Range[UInt[64], UInt[1]](current = 0, stop = 5, step = 1)
Range[UInt[64], Int](current = 0, stop = 5, step = 2)
]=] "range stop must be an integer, found Text" "range step must be an integer, found Bool")

repl([=[var count = (
    3
)
defer:
    count += 2
count

console.write_line("once")?
function increment(inout n: Int):
    n += 1

increment(inout count)
val (left, right) = (count, count + 1)
val only = Shared("identity")
val same = only
only == same
:type left
f"{left}/{right}"
val passage = """first

:quit
last"""

passage.scalar_length()
@entry
function launch():
    ignore console.write_line("entry runs only when invoked")

count
:quit
999
]=] 0 "3\nonce\ntrue\nInt\n\"6/7\"\n17\n6\n")

repl([=[var state = 10
val frozen = 2
frozen += 1
if true:
    state += 1
    val hidden = 99

hidden
enum Problem:
    Failed

function fail() -> Result[Unit, Problem]:
    return Err(Problem.Failed)

if true:
    state += 100

if true:
    state += 100
    ignore console.write_line("visible")
    fail()?
function never_committed() -> Int:
    return 7

state
never_committed()
if true:
    state += 100
    assert false, "critical"

state
fail()
val retained_error = fail()
val callback: (Int) -> Int effects [] = n => n
:reset
state
]=] 1 "visible\n111\n111\nResult[Unit, Problem].Err(error = Problem.Failed)\n"
    "E_MUTABILITY.*immutable binding" "<repl:2>:1:5" "E_NAME.*hidden" "E_REPL_RESULT.*Problem.Failed"
    "E_FUNCTION.*never_committed|E_NAME.*never_committed" "E_ASSERT.*critical" "E_REPL_STATE.*Result-bearing"
    "E_NAME.*state")

repl("val answer = (\n    1\n" 1 "" "E_SYNTAX.*unclosed delimiter")
repl("val x = 1\nval y = (\n    x + 1)\n\ny" 0 "2\n")
repl("val x = (\n    1)\nval x = 2\nval y = (\n\n1 + 1\n" 1 "2\n" "duplicate binding 'x'")
repl("val top = (\n    later())\nfunction later() -> Int:\n\n    return 17\n\ntop\n" 0 "17\n")

repl([=[val score = 57
val category = if score >= 80:
    "high"
elif score >= 50:
    "medium"
else:
    "low"

category
val copy = do:
    val score = score + 1
    score

copy
score
:quit
]=] 0 "\"medium\"\n58\n57\n")

repl([=[function checked() -> Result[Int, Bool]:
    return Err(false)

val answer = do -> Int:
    val part = do -> Result[Int, Bool]:
        val n = checked()?
        Ok(n)
    match part:
        case Ok(value):
            value
        case Err(_):
            return 17

answer
:quit
]=] 0 "17\n")

repl([=[ignore console.write_line("once")
var counts = {
    "pear": 2,
    "apple": 1,
}

:type counts
counts
counts.put("pear", 3)
counts
from std.collections import Map, Set
var nested: Map[Int, Map[Text, Int]] = {1: counts, 2: {}}
ignore counts.remove("pear")
nested
var ids = Set::[Int].from_values([2, 1, 2])
ids
ids.add(7)
from std import list
function twice(n: Int) -> Int:
    effects []
    return n * 2

list.map(ids.values(), twice)
:reset
import std.collections as c
val empty: c.Map[Int, Int] = {}
empty
]=] 0 [=[once
std::collections::Map[Text, Int]
{"apple": 1, "pear": 2}
Option[Int].Some(value = 2)
{"apple": 1, "pear": 3}
{1: {"apple": 1, "pear": 3}, 2: {}}
Set([1, 2])
true
[2, 4, 14]
{}
]=])

repl([=[var m = {"a": 1}
if true:
    ignore m.put("b", 7)
    ignore {m.length(): 3, m.length(): 4}

m
from std.collections import locate
import extra
from std.collections import Map
val Map = 15
val x: Map[Int, Text] = {}
x
:reset
val y: Map[Int, Text] = {}
m
]=] 1 "{\"a\": 1}\n{}\n" "E_ASSERT.*duplicate key" "E_VISIBILITY.*locate" "<std.collections>"
    "E_IMPORT.*cannot load module" "duplicate binding 'Map'" "unknown type 'Map'" "unknown local binding 'm'")

repl([=[from std import list
function show():
    ignore console.write_line("original")

from std import numbers as console
show()
val data = [1, 2]
list.fold(data, 0, (a, b) => a + b)
]=] 0 "original\n3\n")

repl([=[from std.collections import (
    Map,
    Set,
)
assert false, "rollback"

val lost: Map[Int, Int] = {}
from std.collections import Map
var fresh: Map[Int, Int] = {}
fresh
]=] 1 "{}\n" "E_ASSERT.*rollback" "unknown type 'Map'")

repl([=[val counts = {"a": 1}
:help counts
:help counts.get
from std import list
:help list
:help list.replace_at
:help list.map
from std.list import fold as reduce
:help reduce
function square(
    n: Int,
) -> Int:
    return n * n

:help square
]=] 0 [=[std::collections::Map[Text, Int]
  accumulate
  accumulate_bounded
  contains
  entries
  get
  is_empty
  iter
  keys
  length
  put
  remove
  values
function get(borrow self: Self, key: K) -> Option[V]:
Returns the stored value or None if the key is absent.
LengthMismatch
ZipError
all
any
binary_search
binary_search_by
collect
collect_up_to
contains
filter
filter_map
find
fold
index_of
lower_bound
lower_bound_by
map
median_bounds
median_bounds_with
nth_sorted
nth_sorted_pair
nth_sorted_pair_with
nth_sorted_with
partition_point
replace_at
rolling_best_with
rolling_fold
rolling_max
rolling_min
rolling_sum
sorted
sorted_by
sorted_with
top
top_by
top_with
try_fold
try_map
try_zip_with
upper_bound
upper_bound_by
zip_exact
zip_with
function replace_at[T](inout values: List[T], index: UInt[64], replacement: T) -> T:
    effects [mutate]
Replace an existing element without shifting its neighbors and return the old value.
function map[T, U](values: List[T], transform: (T) -> U effects []) -> List[U]:
function fold[T, A](values: List[T], initial: A, combine: (A, T) -> A effects []) -> A:
function square(
    n: Int,
) -> Int:
]=])
repl([=[from std import collections
:help collections.locate
:help std::collections::locate
:reset
:help collections
]=] 1 "" "E_VISIBILITY" "E_REPL_COMMAND" "E_NAME.*collections")

# Keep bindings and their source locations live across more than 512 cells.
set(many ":mode interpret\n")
set(sum "0")
foreach(i RANGE 1 513)
    string(APPEND many "val v${i} = ${i}\n")
    if(i LESS_EQUAL 150)
        string(APPEND sum " + v${i}")
    endif()
endforeach()
if(REPL_OPTION)
    string(APPEND many ":mode jit\n")
endif()
string(APPEND many "v1 + v513\n${sum}\n")
repl("${many}" 0 "514\n11325\n")
string(REPEAT "x" 4194305 padding)
repl("val saved = 17 # ${padding}\nsaved + 1\n:drop saved\n:reset\n" 0 "18\n")
unset(padding)

if(REPL_OPTION)
    file(WRITE "${input}" [=[
:mode
var a = 1
val untouched = Shared("x")
var b = 2
if true:
    a += 5
    b += a

:mode interpret
f"{a}/{b}"
val same = untouched
:mode jit
same == untouched
if true:
    ignore console.write_line("only once")
    a += 12
    b += 2
    assert false, "rollback"

(a, b)
:stats
:reset
:mode
:stats
]=])
    execute_process(COMMAND "${CLI}" repl "${REPL_OPTION}" INPUT_FILE "${input}"
        RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
    file(REMOVE "${input}")
    if(NOT status STREQUAL "1" OR NOT err MATCHES "E_ASSERT.*rollback.*<repl:11>:5:5" OR
       NOT out MATCHES "^jit\n\"6/8\"\ntrue\nonly once\n[(]6, 8[)]\njit=5 interpret=4 identity_fallbacks=2 peak_mapped_bytes=[1-9][0-9]* hits=0 cached_bytes=[1-9][0-9]*\njit\njit=0 interpret=0 identity_fallbacks=0 peak_mapped_bytes=0 hits=0 cached_bytes=0\n$")
        message(FATAL_ERROR "Unexpected mixed-mode session [${out}], [${err}]")
    endif()
endif()

# A cached invocation must read current values, attribute a failure to
# the *current* cell and preserve the last committed snapshot.
repl([=[:mode jit
var n = 2
if true:
    n -= 1
    assert n > 0

if true:
    n -= 1
    assert n > 0

n
]=] 1 "1\n" "E_ASSERT.*<repl:4>:3:5")

if(REPL_OPTION)
    string(REPEAT "count += 1\n" 250 increments)
    file(WRITE "${input}" "var count = 0\nval token = Shared(123)\n${increments}:stats\ncount\n:mode interpret\n:stats\n")
    execute_process(COMMAND "${CLI}" repl --jit INPUT_FILE "${input}" RESULT_VARIABLE status
        OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
    file(REMOVE "${input}")
    if(NOT status STREQUAL "0" OR NOT err STREQUAL "" OR
       NOT out MATCHES "^jit=251 interpret=1 identity_fallbacks=1 peak_mapped_bytes=[1-9][0-9]* hits=249 cached_bytes=[1-9][0-9]*\n250\njit=252 interpret=1 identity_fallbacks=1 peak_mapped_bytes=[1-9][0-9]* hits=249 cached_bytes=0\n$")
        message(FATAL_ERROR "Unexpected repeated cell counters [${out}], [${err}]")
    endif()
endif()

repl([=[var counts = {"pear": 2}
:complete coun
:complete counts.ge
:complete counts.pai
:complete :help counts.pu
:complete :mode j
:complete :re
:complete from std.collections import Ma
:complete from std.collections import loc
:complete "coun
:complete # coun
from std import list as tools
:complete tools.try_
:complete tools.zip
:complete tools.sort
tools.sorted([3, 1, 2])
val words = ["abc"]
:complete words.ap
:complete words.le
struct Box:
    label: Text
    module secret: Int = 0

val item = Box("text")
:complete item.la
:complete item.se
:complete item.label.sca
function noisy() -> Int:
    ignore console.write_line("never run")
    return 3

:complete nois
:reset
:complete counts.ge
:complete tools.try_
]=] 0 "counts\nget\nput\njit\nreload\nreplace\nreset\nMap\nMapError\ntry_fold\ntry_map\ntry_zip_with\nzip_exact\nzip_with\nsorted\nsorted_by\nsorted_with\n[1, 2, 3]\nappend\nlength\nlabel\nscalar_length\nnoisy\n")

# A changed invocation budget also applies to an already cached JIT cell.
repl([=[:steps
:steps 1000
var x = 1
x += 1
:steps 1
x += 1
:steps 1000
x += 1
:steps 0
:steps
x
:steps off
:steps
x += 1
x
]=] 1 "off\n1000\n3\noff\n4\n" "E_LIMIT.*execution step budget" "E_ARGUMENT.*positive decimal")

# A smaller limit must also account for retained values outside the current cell.
repl([=[:complete :limits list-
var x: List[Int] = [1, 2]
:limits list-elements 1
:limits bigint-live-bytes 15
:limits list-elements 3
x.append(3)
x.append(3)
x
val text = "hello"
:limits blob-bytes 4
:limits blob-live-bytes 7
val other = "abc"
:limits blob-live-bytes 32
text
:reset
:limits
]=] 1 "list-elements\nlist-live-bytes\nlist-work-bytes\n[1, 2, 3]\n\"hello\"\nlist-elements 3\nlist-live-bytes off\nlist-work-bytes off\nblob-bytes off\nblob-live-bytes 32\nbigint-live-bytes off\n"
    "E_LIMIT.*existing REPL values" "E_LIMIT.*List exceeds element budget" "E_LIMIT.*REPL retained value budget")

# A large execution budget must not force a worst-case host result allocation.
repl([=[:limits list-live-bytes 268435456
var words: List[Text] = ["ok"]
words.append("yes")
words
]=] 0 "[\"ok\", \"yes\"]\n")

repl([=[val data = "é".encode_utf8()
:complete data.co
data.count_byte(195)
data.count_byte(256)
val n = 1
data.count_byte(n)
data.count_byte()
"abc".count_byte(65)
]=] 1 "contains\ncount_byte\n1\n" "E_LITERAL.*UInt.8." "E_TYPE.*expected UInt.8." "E_ARGUMENT.*one positional" "E_NAME.*count_byte")

repl([=[:complete files.ch
]=] 0 "chunks\n")

repl([=[:complete files.text_
]=] 0 "text_chunks\n")

repl([=[:complete stdin.
function read_one() -> Result[Bytes, FileError]:
    for part in stdin.chunks(1):
        return part
    return Ok("".encode_utf8())

read_one()
42
]=] 0 "chunks\nlines\ntext_chunks\nResult[Bytes, FileError].Err(error = FileError.Unavailable)\n42\n")
repl([=[:complete stderr.
:complete stdout.write_b
]=] 0 "write\nwrite_bytes\nwrite_line\nwrite_bytes\n")
repl([=[ignore stderr.write_line("diagnostic")
ignore stdout.write_bytes("payload".encode_utf8())
]=] 0 "payload" "^diagnostic\n$")
repl([=[:complete FileE
:complete FileError.T
:complete FileError.NoS
:complete FileError.Pub
:complete ConsoleError.W
:complete ProcessStatus.
]=] 0 "FileError\nTimedOut\nTooLarge\nNoSpace\nPublishedWithCleanupError\nWriteFailed\nExited\nSignaled\n")
# Retained input in private fields does not consume the display budget.
string(REPEAT "x" 9000 suffix)
repl("from std import bytes\nval parts = bytes.rsplit(b\"${suffix},a\", b\",\")\n:complete parts.\nparts.next()\n" 0 [=[iter
next
Option[(Bytes, std::bytes::RSplit)].Some(value = (b"a", std::bytes::RSplit(...)))
]=])
repl("from std import text\nval parts = text.rsplit(\"${suffix},a\", \",\")\n:complete parts.\nparts.next()\n" 0 [=[iter
next
Option[(Text, std::text::RSplit)].Some(value = ("a", std::text::RSplit(...)))
]=])
repl("from std import text\nval parts = text.split(\"a,${suffix}\", \",\")\n:complete parts.\nparts.next()\n" 0 [=[iter
next
Option[(Text, std::text::Split)].Some(value = ("a", std::text::Split(...)))
]=])

repl([=[:complete ",".j
:help b"".join
:complete from std.text import j
",".join(["a", "b"])
b"".join(["bad"])
",".join()
",".join([])
]=] 1 [=[join
Bytes.join(parts: List[Bytes]) -> Bytes
join
"a,b"
""
]=] "E_TYPE.*expected Bytes" "E_ARGUMENT.*one positional list")

repl([=[:complete b"".skip
:help b"".skip_any
b"aab".skip_any(b"a")
b"a".skip_any(true)
b"a".skip_any(b"a", false)
b"a".skip_any()
]=] 1 [=[skip_any
Bytes.skip_any(values: Bytes[, start: UInt[64][, stop: UInt[64]]]) -> UInt[64]
First byte outside values in [start, stop), or stop capped at the byte length.
2
]=] "E_TYPE.*expected Bytes" "E_TYPE.*expected UInt.64." "E_ARGUMENT.*positional")

repl([=[val data = b"ababa"
:complete data.rf
:help data.rfind
data.rfind(b"aba")
data.rfind(b"aba", 4)
data.rfind(b"aba", 2)
data.rfind("x")
data.rfind(b"x", true)
data.rfind()
]=] 1 [=[rfind
Bytes.rfind(pattern: Bytes[, stop: UInt[64]]) -> Option[UInt[64]]
Bytes.rfind(pattern: Bytes, start: UInt[64], stop: UInt[64]) -> Option[UInt[64]]
Last complete match in [start, stop). Defaults to the whole input.
Option[UInt[64]].Some(value = 2)
Option[UInt[64]].Some(value = 0)
Option[UInt[64]].None
]=] "E_TYPE.*expected Bytes" "E_TYPE.*expected UInt.64." "E_ARGUMENT.*optional UInt.64. stop")

repl([=[val data = b"abc"
:complete data.f
:help data.find
data.find(b"ac")
data.find(b"bc")
data.find("c")
data.find(b"c", true)
data.find()
data.find_any(b"bc")
data.find_any(b"ab", 1)
data.find_any(b"a", 18446744073709551615)
data.find_any("b")
data.find_any(b"c", true)
data.find_any()
]=] 1 "find\nfind_any\nBytes.find(pattern: Bytes[, start: UInt[64]]) -> Option[UInt[64]]\nBytes.find(pattern: Bytes, start: UInt[64], stop: UInt[64]) -> Option[UInt[64]]\nOption[UInt[64]].None\nOption[UInt[64]].Some(value = 1)\nOption[UInt[64]].Some(value = 1)\nOption[UInt[64]].Some(value = 1)\nOption[UInt[64]].None\n" "E_TYPE.*expected Bytes" "E_TYPE.*expected UInt.64." "E_ARGUMENT.*positional")
repl([=[:complete from std.reader import re
from std import reader
:complete reader.sk
:help reader.read
]=] 0 "read\nread_up_to\nrecords\nskip\nfunction read[T, S: Input[Result[T, E]], E](inout source: S) -> Result[Option[T], E]:\n")
repl([=[:complete Inp
from std import reader
:complete reader.f
:complete reader.try_
]=] 0 "Input\nfind\nfind_indexed\nfind_map\nfind_map_indexed\nfind_map_numbered\nfind_numbered\nfold\nfold_by\nfold_by_bounded\nframe_buffer\ntry_fold\ntry_fold_by\ntry_fold_by_bounded\n")
repl([=[:complete Conte
struct TestScope:
    name: Text

extend TestScope:
    function provide(borrow self: Self) -> Text:
        return self.name
    function close(take self: Self) -> Unit:
        pass

val greeting = with val who = TestScope("reader"):
    "hello " + who

greeting
:quit
]=] 0 "Context\n\"hello reader\"\n")
repl([=[val failed = with val rows = files.lines(""):
    match rows.next():
        case Some(Err(_)):
            true
        case _:
            false

failed
:quit
]=] 0 "true\n")
repl([=[function relay(take x: Text) -> Text:
    val y = take x
    return take y

relay(take "hello")
val original = "before"
val moved = take original
original
:quit
]=] 1 "\"hello\"\n\"before\"\n" "E_MOVE")
repl([=[:complete @non
@noncopyable
struct Key:
    id: Int

function read(borrow key: Key) -> Int:
    return key.id

read(Key(5))
val persistent = Key(7)
:quit
]=] 1 "noncopyable\n5\n" "E_REPL_STATE")
repl([=[:complete @res
@resource
struct Guard:
    id: Int

extend Guard:
    function close(take self: Self):
        pass

function use_guard():
    val guard = Guard(2)
    Guard.close(take guard)

use_guard()
Guard(3)
:quit
]=] 1 "resource\n" "E_RESOURCE")

# A mixed-error cell preserves external output and rolls back bindings.
repl([=[function bad() -> Result[Unit, Text]:
    return Err("details")

var count = 0
if true:
    count += 1
    stdout.write_line("before")?
    bad()?

count
]=] 1 "before\n0\n" "E_REPL_RESULT.*: \"details\"")

repl([=[@resource
struct Handle:
    name: Text
extend Handle:
    function close(take self: Self):
        pass
function failed() -> Result[Unit, Handle]:
    return Err(Handle("owner"))

if true:
    stdout.write_line("before")?
    failed()?

]=] 1 "" "E_RESOURCE.*Handle" "failed[(][)]")

repl([=[from std import reader, collections
:help reader.GroupError
:help reader.GroupError.Read
:complete reader.GroupError.
:complete :help reader.GroupError.L
:help collections.GroupLimit
:help collections.Map
from std.reader import GroupError as Failure
:complete Failure.R
:help Failure.Limit
struct Local:
    var count: Int

:help Local
enum Kind:
    Good
    Bad(message: Text)

:help Kind
:complete :help Ki
:complete reader.Unknown.
]=] 0 [=[enum reader.GroupError[E]:
  Read(reason: E)
  Limit(reached: GroupLimit)
Read(reason: E)
Limit
Read
Limit
struct collections.GroupLimit:
  max_groups: UInt[64]
struct collections.Map[K, V]:
Read
Limit(reached: GroupLimit)
struct Local:
  var count: Int
enum Kind:
  Good
  Bad(message: Text)
Kind
]=])

# Inspection uses the current scope but never invokes either engine.
repl([=[:type 9.0 ** 0.5
:type 1 // 0
:type console.write_line("never")
:type console.write_line("never")?
:type {"a": 5}
:modules
:stats
from std import list
var data = [1, 2]
:type data.append(4)
:type data[100]
:type data.get(0)
:type list.sorted_by(data, x => -x)
:complete :type data.le
:complete :type list.sor
data
]=] 0 [=[Float[64]
Int
Result[Unit, ConsoleError]
Unit
std::collections::Map[Text, Int]
jit=0 interpret=0 identity_fallbacks=0 peak_mapped_bytes=0 hits=0 cached_bytes=0
Unit
Int
Option[Int]
List[Int]
length
sorted
sorted_by
sorted_with
[1, 2]
]=])

repl([=[var n = 0
function next_value(inout x: Int) -> Int:
    x += 1
    return x

:type next_value(inout n)
:type n = 5
:type val x = 4
:type (1
:type 9 ** 0.5
:type
n
next_value(inout n)
]=] 1 "Int\n0\n1\n" "E_REPL_COMMAND.*single complete expression" "E_TYPE.*Float base" "expected an expression after :type")

# Ambient effects come from MIR. Mutation of a saved place is visible
# across cells, including receiver methods and indexed inout arguments.
repl([=[:effects 2 ** 100
:effects console.write_line("never")
:effects console.write_line("never")?
:effects files.read_text("missing")
:effects Shared(1)
:stats
var data = [1, 2]
:effects data
:effects data.get(0)
:effects data.append(3)
data
function bump(inout x: Int) -> Int:
    x += 1
    return x

:effects bump(inout data[0])
data
function log(inout n: Int) -> Result[Unit, ConsoleError]:
    n += 1
    return console.write_line("never")

:effects log(inout data[1])
function build() -> List[Int]:
    var local = [1]
    local.append(2)
    return local

:effects build()
function advertised() -> Int:
    effects [io]
    return 42

:effects advertised()
:complete :effects data.ap
:complete :eff
data
struct Box:
    var items: List[Int]

var box = Box([0])
:effects box.items.append(1)
box
function touch(inout i: Int) -> Int:
    return i

:effects touch(inout box.items[0])
:effects box.items[touch(inout box.items[0])]
box
]=] 0 [=[[]
[io]
[io]
[io]
[identity]
jit=0 interpret=0 identity_fallbacks=0 peak_mapped_bytes=0 hits=0 cached_bytes=0
[]
[]
[mutate]
[1, 2]
[mutate]
[1, 2]
[mutate, io]
[]
[io]
append
effects
[1, 2]
[mutate]
Box(items = [0])
[mutate]
[mutate]
Box(items = [0])
]=])

repl([=[:effects
:effects val x = 1
:effects console.write_line(1)
:effects 1 // 0
:effects {"k": 3}
:modules
]=] 1 "[]\n[]\n" "E_REPL_COMMAND.*expected an expression after :effects" "single complete expression after :effects" "E_TYPE")

# Typed completion must never run the receiver or commit an implicit import.
repl([=[:complete files.read_text("no-such-file").ma
:complete files.read_text("no-such-file")?.sca
:complete "a.b)]".enc
:complete f"abc {1}".sca
:complete [1,2].le
:complete {"a": 1}.ke
:complete {"a": 1}.pa
:complete :effects console.write_line("never").rec
:complete :type (1.0 / 0.0).to
:complete list.unknown().foo
:stats
:modules
from std import list
var words = ["abc", "x"]
:complete list.sorted(words)[0].sca
:complete words[200].enc
:complete console.write_line(words[0].sca
:complete val lines = list.sorted_by(words, x => x.scalar_length()).le
:complete words[0].encode_utf8().dec
:complete words[0].encode_utf8().decode_utf8().or
function noisy() -> Text:
    ignore console.write_line("unexpected")
    return "a"

:complete noisy().sca
:complete (noisy() + noisy()).sca
:complete "broken.sca
:complete # noisy().sca
:complete words[0].unknown().ap
words
struct Box:
    label: Text
    module secret: Int = 0

:complete Box("ok").
:complete Box("ok").label.sca
:complete [Box("ok")][0].
:complete record(label = "ok").la
:complete "hello".encode_utf8().decode_utf8().
:complete 1.0.to
:complete files.read_text("no").recover(e => "unknown").sca
:complete unknown(abc).
]=] 0 [=[map
map_error
scalar_length
encode_utf8
scalar_length
length
keys
recover
to_be_bytes
to_le_bytes
to_text
jit=0 interpret=0 identity_fallbacks=0 peak_mapped_bytes=0 hits=0 cached_bytes=0
scalar_length
encode_utf8
scalar_length
length
decode_utf8
or_else
scalar_length
scalar_length
["abc", "x"]
label
scalar_length
label
label
and_then
err
is_err
is_ok
map
map_error
ok
or_else
recover
value_or
to_be_bytes
to_le_bytes
to_text
scalar_length
]=])

repl([=[from std import numbers
"12" |> (s => Ok(numbers.parse_int(s)? + 1))
"x" |> (s => Ok(numbers.parse_int(s)? + 1))
]=] 0 [=[Result[Int, std::numbers::IntParseError].Ok(value = 13)
Result[Int, std::numbers::IntParseError].Err(error = std::numbers::IntParseError.InvalidSyntax)
]=])

repl([=[from std import numbers
function positive(n: Int) -> Result[Int, Text]:
    if n <= 0:
        return Err("not positive")
    return Ok(n)

"12" |> (s => positive(numbers.parse_int(s)?))
"0" |> (s => positive(numbers.parse_int(s)?))
"x" |> (s => positive(numbers.parse_int(s)?))
]=] 0 [=[Result[Int, Text | std::numbers::IntParseError].Ok(value = 12)
Result[Int, Text | std::numbers::IntParseError].Err(error = Text("not positive"))
Result[Int, Text | std::numbers::IntParseError].Err(error = std::numbers::IntParseError(std::numbers::IntParseError.InvalidSyntax))
]=])

repl([=[from std import result, iter, numbers, text
:help result.partition
result.partition([Ok(2), Err("a"), Ok(1), Err("a")])
text.split("2,x,3", ",") |> iter.map(it, numbers.parse_int) |> result.partition
]=] 0 [=[function partition[S: Iterable[C], C: Iterator[Result[T, E]], T, E](source: S) -> (List[T], List[E]):
Split a finite iterable of results into (values, errors), preserving order within each list.
([2, 1], ["a", "a"])
([2, 3], [std::numbers::IntParseError.InvalidSyntax])
]=])

repl([=[from std import result
:help result.partition_indexed
result.partition_indexed([Ok(2), Err("x"), Ok(5), Err("x")], start = 1)
]=] 0 [=[function partition_indexed[S: Iterable[C], C: Iterator[Result[T, E]], T, E](source: S, start: UInt[64] = 0) -> (List[(UInt[64], T)], List[(UInt[64], E)]):
Keep the original position of each Ok and Err. Use start = 1 for line numbers.
([(1, 2), (3, 5)], [(2, "x"), (4, "x")])
]=])

repl([=[function maybe() -> Option[Result[Int, Text]]:
    return Some(Ok(3))

:complete maybe().tr
:help maybe().transpose
maybe().transpose()
:complete Some(1).tr
function attempt() -> Result[Option[Int], Text]:
    return Err("bad")

:complete attempt().tr
:help attempt().transpose
attempt().transpose()
]=] 0 [=[transpose
function transpose(self: Self) -> Result[Option[T], E]:
Move Result outside Option. None becomes Ok(None), and Some(Err(e)) becomes Err(e).
T = Int, E = Text
Result[Option[Int], Text].Ok(value = Option[Int].Some(value = 3))
transpose
function transpose(self: Self) -> Option[Result[T, E]]:
Move Option outside Result. Ok(None) becomes None, and Err(e) becomes Some(Err(e)).
T = Int, E = Text
Option[Result[Int, Text]].Some(value = Result[Int, Text].Err(error = "bad"))
]=])

# A rejected top-level ? leaves the cursor untouched for the corrected cell.
repl([=[from std import iter, text
var fields = text.split_whitespace("Alice 25 Berlin")
val name = iter.next(inout fields)?
val name = do -> Option[Text]:
    Some(iter.next(inout fields)?)

name
iter.next(inout fields)
]=] 1 [=[Option[Text].Some(value = "Alice")
Option[Text].Some(value = "25")
]=] "top level of a REPL cell" "do -> Option" "<repl:3>:1:35")

# Propagation outside a pipeline lambda targets the cell. Inside, it targets the lambda.
repl([=[[1] |> (items => items.get(0))?
[1] |> (items => items.get(0)?)
[1] |> (items => Some(items.get(0)? + 1))
[1] |> (items => Some(items.get(1)? + 1))
[1].get(0).ok_or("missing")?
]=] 1 "Option[Int].Some(value = 2)\nOption[Int].None\n1\n" "Choose an error for None"
    "lambda to return Option, found Int" "lambda result inferred here")

repl([=[:complete "a".strip_
:help "a".strip_prefix
]=] 0 [=[strip_prefix
strip_suffix
Text.strip_prefix(prefix: Text) -> Option[Text]
Remove one exact match. None if absent.
]=])

repl([=[:complete b"a".split_o
:help b"a".rsplit_once
:help b"a".strip_suffix
:help b"a".eq_ignore_ascii_case
]=] 0 [=[split_once
Bytes.rsplit_once(separator: Bytes) -> Option[(Bytes, Bytes)]
Split at the last match. Empty or absent separator gives None.
Bytes.strip_suffix(suffix: Bytes) -> Option[Bytes]
Remove one exact match. None if absent.
Bytes.eq_ignore_ascii_case(other: Bytes[, start: UInt[64], stop: UInt[64]]) -> Bool
Compare ignoring ASCII letter case only. Invalid ranges give false.
]=])

repl([=[:complete "a".split_o
:help "a".rsplit_once
]=] 0 [=[split_once
Text.rsplit_once(separator: Text) -> Option[(Text, Text)]
Split at the last match. Empty or absent separator gives None.
]=])

repl([=[:complete [1,2].get(0).
:type [1].get(0).ok_or_else(() => "oops")
:help [1,2].get(0).ok_or
:help [1,2].get(0).map
:type [1].get(1).map(n => f"{n}")
[1].get(1).or_else(() => Some(3)).value_or_else(() => 0)
]=] 0 [=[and_then
filter
is_none
is_some
is_some_and
map
ok_or
ok_or_else
or_else
value_or
value_or_else
Result[Int, Text]
function ok_or[E](self: Self, error: E) -> Result[T, E]:
Return Ok for Some or Err with the supplied error for None.
T = Int
function map[U](self: Self, transform: (T) -> U effects []) -> Option[U]:
Transform the value inside Some. Skip the callback for None.
T = Int
Option[Text]
3
]=])

# Documentation must only inspect the receiver, even when it could fail or perform I/O.
repl([=[:help files.read_text("notes.txt")
:help files.read_text("notes.txt").map_error
:help {"a": 42}.get
:help "abc".scalar_length
:help [1,2].get
:help [1,2].append
:help [1,2].insert
:help [1,2].remove_at
:complete (42 as UInt[16]).to_
:help (42 as UInt[16]).to_be_bytes
:complete (1.5).to_
:help (1.5).to_le_bytes
:help b"".read_le
:complete b"".read_be_
:help b"".read_be_at
:complete b"".to_
:help b"".to_array
:help array.fill(0 as UInt[8], 2).to_bytes
:complete [1,2].to_
:help [1,2].to_array
:help [1,2].try_slice
:help files.read_text("notes.txt")?.encode_utf8
:help record(name = "A").name
:help (1 // 0).try_as
:complete :help files.read_text("notes.txt").ma
:stats
:modules
function noisy() -> Text:
    ignore console.write_line("never")
    return "a"

:help noisy().get
:help [noisy()][5].encode_utf8
:help console.write_line("not printed").recover
]=] 0 [=[Result[Text, FileError]
  and_then
  err
  is_err
  is_ok
  map
  map_error
  ok
  or_else
  recover
  value_or
function map_error[F](self: Self, transform: (E) -> F effects []) -> Result[T, F]:
Transform only the error. A successful value passes through unchanged.
T = Text, E = FileError
function get(borrow self: Self, key: K) -> Option[V]:
Returns the stored value or None if the key is absent.
Text.scalar_length() -> UInt[64]
List[Int].get(index) -> Option[Int]
List[Int].append(value: Int) -> Unit
Requires a mutable list.
List[Int].insert(index, value: Int) -> Unit
Requires a mutable list. The index must be between zero and length(), inclusive.
List[Int].remove_at(index) -> Int
Removes and returns the element at an existing index. Requires a mutable list.
to_be_bytes
to_le_bytes
UInt[16].to_be_bytes() -> Bytes
to_be_bytes
to_le_bytes
to_text
Float[64].to_le_bytes() -> Bytes
Bytes.read_le::[T]() -> Option[T]
Requires a fixed-width integer or Float, exact length and canonical padding.
read_be_at
Bytes.read_be_at::[T](offset: UInt[64]) -> Option[T]
Reads a fixed-width integer or Float at a byte offset. Returns None for missing bytes or invalid padding.
to_array
Bytes.to_array(N) -> Option[Array[UInt[8], N]]
Omit N when the expected Option fixes the array length. An explicit N must be constant. Returns None if the length differs.
Array[UInt[8], 2].to_bytes() -> Bytes
to_array
List[Int].to_array(N) -> Option[Array[Int, N]]
Omit N when the expected Option fixes the array length. An explicit N must be constant. Returns None if the length differs.
List[Int].try_slice(start, stop[, step]) -> Result[List[Int], SequenceError]
Text.encode_utf8() -> Bytes
name: Text
Int.try_as::[T]() -> Result[T, ConversionError]
map
map_error
jit=0 interpret=0 identity_fallbacks=0 peak_mapped_bytes=0 hits=0 cached_bytes=0
Text.get(index) -> Option[Char]
Text.encode_utf8() -> Bytes
function recover(self: Self, fallback: (E) -> T effects []) -> T:
Return the successful value or compute a fallback from the error.
T = Unit, E = ConsoleError
]=])

repl([=[:help {"key": 2}.pairs
:help files.read_text("").missing
:help (1
:help "ok".get
]=] 1 "Text.get(index) -> Option[Char]\n" "E_NAME.*pairs" "E_NAME.*missing" "E_REPL_COMMAND")

# Retain the first and last closures across a large live code set.
string(REPEAT " + x" 150 terms)
set(cells "")
foreach(index RANGE 0 119)
    string(APPEND cells "val f${index}: (Int) -> Int effects [] = x => x${terms}\n")
endforeach()
repl("${cells}f0(1) + f119(1)\n:reset\n42\n" 0 "302\n42\n")

# Reassigning an existing callback does not create a declaration. Its source
# must outlive the assigning cell even when only a nested capture still uses it.
repl([=[var f: (Int) -> Int effects [] = x => x
f = x => 42 // x
val old: (Int) -> Int effects [] = x => f(x)
f = x => x + 1
old(0)
f(0)
]=] 1 "1\n" "E_DIVIDE_ZERO" "<repl:2>:1:13" "f = x => 42 // x")

repl([=[val data = [1, 2, 3]
var count = 10
val shift: (Int) -> Int effects [] = x => x + count
:vars
:complete :dr
:complete :va
:complete :drop count d
:complete :drop count c
:drop data count
:limits list-elements 1
:vars
shift(3)
val count = "freed"
:vars
:drop shift
:drop count
:vars
]=] 0 [=[val data: List[Int]
var count: Int
val shift: (Int) -> Int effects []
drop
vars
data
val shift: (Int) -> Int effects []
13
val shift: (Int) -> Int effects []
val count: Text
]=])

repl([=[val (a, b) = (1, 2)
:drop a missing
:drop a a
:drop
:vars
:drop a
b
a
:drop b
:vars
]=] 1 "val a: Int\nval b: Int\n2\n" "E_NAME.*unknown saved variable" "<repl:2>:1:9"
    "E_REPL_COMMAND.*duplicate variable" "expected one or more variable names" "unknown local binding 'a'")

repl([=[:mode interpret
val f: (Int) -> Int effects [] = x => 45 // x
val g: (Int) -> Int effects [] = x => f(x) * 2
:drop f
g(0)
g(3)
:drop g
:stats
]=] 1 "30\njit=0 interpret=4 identity_fallbacks=0 peak_mapped_bytes=0 hits=0 cached_bytes=0\n"
    "E_DIVIDE_ZERO" "val f: .*45 // x")

# Dropping a binding must recycle both its declaration slot and source bytes.
string(REPEAT "x" 2200 padding)
string(REPEAT "val tmp = 1 # ${padding}\n:drop tmp\n" 520 cycles)
repl(":mode interpret\nfrom std import list\nfunction double(n: Int) -> Int:\n    return n * 2\n\n${cycles}double(21)\nlist.collect(range(2))\n" 0 "42\n[0, 1]\n")

repl([=[from std import json
:complete json.decode_
json.decode_string_array("[\"猫\", 42]", max_items = 2)
json.decode_string_array("[]", max_items = 0)
json.decode_string_array("[\"x\"]", max_items = 0)
json.decode_string_array("[\"x\",]", max_items = 1)
json.decode_string_array("[\"x\", \"unfinished", max_items = 1)
json.decode_string_array("[\r\n\t\"x\"\r\n]", max_items = 1)
]=] 0 [=[decode_bytes
decode_string_array
decode_string_object
Result[List[Text], std::json::ArrayDecodeError].Err(error = std::json::ArrayDecodeError.InvalidArray(offset = 8))
Result[List[Text], std::json::ArrayDecodeError].Ok(value = [])
Result[List[Text], std::json::ArrayDecodeError].Err(error = std::json::ArrayDecodeError.TooManyItems(limit = 0))
Result[List[Text], std::json::ArrayDecodeError].Err(error = std::json::ArrayDecodeError.InvalidArray(offset = 5))
Result[List[Text], std::json::ArrayDecodeError].Err(error = std::json::ArrayDecodeError.TooManyItems(limit = 1))
Result[List[Text], std::json::ArrayDecodeError].Ok(value = ["x"])
]=])

repl([=[from std import json
json.decode_bytes(b"[]\xff", 8, 128)
json.decode_bytes(b"[1,]", 8, 128)
json.decode_bytes(b"[1]", 8, 128).map(doc => doc.value())
]=] 0 [=[Result[std::json::Document, std::json::ByteDecodeError].Err(error = std::json::ByteDecodeError.Encoding(error = EncodingError.InvalidUtf8(offset = 2)))
Result[std::json::Document, std::json::ByteDecodeError].Err(error = std::json::ByteDecodeError.Syntax(error = std::json::ParseError.Invalid(offset = 3)))
Result[std::json::Value, std::json::ByteDecodeError].Ok(value = std::json::Value.Array)
]=])

repl([=[from std import json
json.decode("null", 0, 1).map(d => d.value())
json.decode("[]", 0, 1)
json.decode("[]", 1, 0)
json.decode("[{\"n\":null}]", 2, 3).map(d => d.at(0).and_then(o => o.field("n")).map(n => n.value()))
json.decode("[{\"n\":null}]", 2, 3).map(d => d.at(0).and_then(o => o.field("m")).map(n => n.value()))
]=] 0 [=[Result[std::json::Value, std::json::ParseError].Ok(value = std::json::Value.Null)
Result[std::json::Document, std::json::ParseError].Err(error = std::json::ParseError.DepthLimit(offset = 0))
Result[std::json::Document, std::json::ParseError].Err(error = std::json::ParseError.NodeLimit(offset = 0))
Result[Option[std::json::Value], std::json::ParseError].Ok(value = Option[std::json::Value].Some(value = std::json::Value.Null))
Result[Option[std::json::Value], std::json::ParseError].Ok(value = Option[std::json::Value].None)
]=])

repl([=[:complete @derive(D
:complete @derive(Deserialize, S
:complete @derive(Serialize, St
:complete @derive(StrictDeserialize, S
from std import json
@derive(Deserialize)
struct Value:
    code: UInt[8]

json.deserialize::[Value]("{\"code\":9}", 1, 2)
json.deserialize::[Value]("{\"code\":256}", 1, 2)
]=] 0 [=[Deserialize
Serialize
StrictDeserialize
Serialize
Result[Value, std::json::BindError].Ok(value = Value(code = 9))
Result[Value, std::json::BindError].Err(error = std::json::BindError.OutOfRange(offset = 8))
]=])

# A cell ending inside the left-hand index must wait for the next line.
repl([=[var xs = [1, 2]
xs[
    0] += 2
xs
]=] 0 "[3, 2]\n")

repl([=[from std import numbers
:complete numbers.pa
:help numbers.parse_int_limited
numbers.parse_int_limited("+07", max_digits = 1)
]=] 0 [=[parse_int
parse_int_limited
function parse_int_limited(value: Text, max_digits: UInt[64]) -> Result[Int, IntParseError]:
Count digits including leading zeros, excluding the sign. Stop at the first excess digit.
Result[Int, std::numbers::IntParseError].Err(error = std::numbers::IntParseError.TooLong)
]=])

repl([=[:help "1".parse_int
"256".parse_int::[UInt[8]]()
]=] 0 [=[Text.parse_int::[T]([max_bytes: UInt[64]]) -> Result[T, IntegerParseError]
Decimal Int[N] or UInt[N] with an optional sign.
Result[UInt[8], IntegerParseError].Err(error = IntegerParseError.OutOfRange)
]=])

repl([=[:help b"1".parse_int
:complete b"1".par
b"65536".parse_int::[UInt[16]]()
]=] 0 [=[Bytes.parse_int::[T]([max_bytes: UInt[64]]) -> Result[T, IntegerParseError]
ASCII decimal Int[N] or UInt[N] with an optional sign. No UTF-8 decoding.
parse_float
parse_int
Result[UInt[16], IntegerParseError].Err(error = IntegerParseError.OutOfRange)
]=])

repl([=[:help b"1".parse_float
b"1.0".parse_float::[Float[64]](max_bytes = 2)
]=] 0 [=[Bytes.parse_float::[F]([max_bytes: UInt[64]]) -> Result[F, FloatParseError]
ASCII Float[32] or Float[64]. No UTF-8 decoding.
Result[Float[64], FloatParseError].Err(error = FloatParseError.TooLong)
]=])

repl([=[:help "1".parse_float
"1.0".parse_float::[Float[64]](max_bytes = 2)
]=] 0 [=[Text.parse_float::[F]([max_bytes: UInt[64]]) -> Result[F, FloatParseError]
Result[Float[64], FloatParseError].Err(error = FloatParseError.TooLong)
]=])

repl([=[:complete "abc".tri
:help "abc".trim
"  abc　".trim()
]=] 0 [=[trim
trim_byte_range
Text.trim() -> Text
Remove leading and trailing Unicode whitespace.
"abc"
]=])

repl([=[:complete "abc".prev_f
:help "abc".prev_field_byte_range
"猫 🌳".prev_field_byte_range(8)
]=] 0 [=[prev_field_byte_range
Text.prev_field_byte_range(end: UInt[64]) -> Option[(UInt[64], UInt[64])]
Skip Unicode whitespace backwards before end and return the previous half-open UTF-8 byte range. None if no field or invalid boundary.
Option[(UInt[64], UInt[64])].Some(value = (4, 8))
]=])

repl([=[:complete "abc".slice_b
:help "abc".slice_bytes
"猫".slice_bytes(0, 1)
]=] 0 [=[slice_bytes
Text.slice_bytes(start: UInt[64], stop: UInt[64]) -> Option[Text]
Half-open UTF-8 byte range. Returns None for invalid bounds or incomplete scalars.
Option[Text].None
]=])

repl([=[:complete "abc".find_b
:complete "abc".rfind_b
:help "abc".find_byte_offset
:help "abc".rfind_byte_offset
"猫a".find_byte_offset("a")
]=] 0 [=[find_byte_offset
rfind_byte_offset
Text.find_byte_offset(pattern: Text[, start: UInt[64]]) -> Option[UInt[64]]
First UTF-8 byte offset at or after start. Invalid boundaries give None.
Text.rfind_byte_offset(pattern: Text[, stop: UInt[64]]) -> Option[UInt[64]]
Last UTF-8 byte offset of a match entirely before stop. Invalid boundaries give None.
Option[UInt[64]].Some(value = 3)
]=])

# Type help lists receiver methods even before a cursor can be constructed.
# Ordinary completion on a type must not suggest instance calls.
repl([=[from std import reader
from std.reader import Lookahead as Ahead
:complete reader.Lookahead.
:complete :help reader.Lookahead.
:complete :help Ahead.read_r
:help Ahead.read_run
:help reader.Lookahead.peek
:complete :help reader.Unknown.
:help reader.Lookahead.item
]=] 1 [=[peek
read
read_if
read_run
read_run_by
read_while
read_run
read_run_by
function read_run[S: Input[Result[T, E]]](inout self: Self, inout source: S, count: UInt[64] = ~0) -> Result[Option[(T, UInt[64])], E]:
Return one value and its run length without building a list.
Self = Lookahead[T, E]
function peek[S: Input[Result[T, E]]](inout self: Self, inout source: S) -> Result[Option[T], E]:
Inspect the next item or error without consuming it from this cursor.
Self = Lookahead[T, E]
]=] "E_NAME.*reader.Lookahead.item")

repl([=[struct Point:
    x: Int

extend Point:
    function zero() -> Point:
        return Point(0)
    function value(self: Self) -> Int:
        return self.x

:complete Point.
:complete :help Point.
:help Point.value
:help Point.zero
val point = Point.zero()
:complete point.
]=] 0 [=[zero
value
x
zero
function value(self: Self) -> Int:
function zero() -> Point:
value
x
]=])

repl([=[:complete :help Op
:complete :help Res
:complete :help Option.tr
:complete Some(1).tr
:help Option.transpose
:help Result.map_error
]=] 0 [=[Option
Result
transpose
function transpose(self: Self) -> Result[Option[T], E]:
Move Result outside Option. None becomes Ok(None), and Some(Err(e)) becomes Err(e).
Self = Option[Result[T, E]]
function map_error[F](self: Self, transform: (E) -> F effects []) -> Result[T, F]:
Transform only the error. A successful value passes through unchanged.
Self = Result[T, E]
]=])

repl([=[:complete :help Lis
:complete List.
:help List.get
:help List.try_slice
:help Shared.get
:help Array.to_bytes
:help Text.get
:help Bytes.get
:help Int.to_le_bytes
:help Float.to_text
:help Text.append
]=] 1 [=[List
List[T].get(index) -> Option[T]
List[T].try_slice(start, stop[, step]) -> Result[List[T], SequenceError]
Shared[T].get() -> T
Array[UInt[8], N].to_bytes() -> Bytes
Text.get(index) -> Option[Char]
Bytes.get(index) -> Option[UInt[8]]
Int[N].to_le_bytes() -> Bytes
Float[N].to_text() -> Text
]=] "E_NAME.*Text.append")

# Aliases reuse resolved receivers, including specialized core methods.
repl([=[## Width in bytes
type Byte = UInt[8]
type Octet = Byte
:help Byte
:help Octet.to_le_bytes
:complete :help Octet.to_
:complete Octet.to_
type Row[Element] = List[Element]
:help Row
:help Row.get
:complete :help Row.ge
## Positive ports
distinct type Port = UInt[16] where value > 0
:help Port
:complete Port.
:complete :help Port.to_
:help Port.try_create
:type Port.try_create(80)
Port.try_create(0)
type Plain = Option[Int]
type Nested = Option[Result[Int, Text]]
:complete :help Plain.tr
:complete :help Nested.tr
:help Nested.transpose
:reset
:complete :help Octe
:complete :help Octet.to_
]=] 0 [=[type Byte = UInt[8]
Width in bytes
UInt[8].to_le_bytes() -> Bytes
to_be_bytes
to_le_bytes
type Row[Element] = List[Element]
List[Element].get(index) -> Option[Element]
get
distinct type Port = UInt[16] where value > 0
Positive ports
try_create
Port.try_create(value: UInt[16]) -> Result[Port, ConstructionError]
Returns Err(ConstructionError.ConstraintViolation) if the constraint fails.
Result[Port, ConstructionError]
Result[Port, ConstructionError].Err(error = ConstructionError.ConstraintViolation)
transpose
function transpose(self: Self) -> Result[Option[T], E]:
Move Result outside Option. None becomes Ok(None), and Some(Err(e)) becomes Err(e).
T = Int, E = Text
]=])

repl([=[distinct type Port = UInt[16] where value > 0
:help Port.try_creat
:help Port.to_le_bytes
type Row[Element] = List[Element]
:help Row.apend
]=] 1 "" "E_NAME.*Did you mean 'try_create'" "no REPL documentation for 'Port.to_le_bytes'" "Did you mean 'append'")

# The diamond has one read method and the stricter inherited effect bound.
repl([=[:help Input
:help Iterator
:help Context
:help FallibleContext.close
:help Iterable.iter
:complete :help Input.n
:complete Input.
## Read one item.
interface Read[T]:
    ## Return one item.
    function read(self: Self) -> T:
        effects [identity]

interface Left[T] extends Read[T]:
    function read(self: Self) -> T:
        effects []

interface Right[T] extends Read[T]:
    function ready(borrow self: Self) -> Bool

## Both branches.
interface Both[Value] extends Left[List[Value]], Right[List[Value]]:
    function reset(inout self: Self)

:help Read
:help Both
:help Both.read
:complete :help Both.re
:complete :help Bo
:reset
:help Input.next
:complete :help Both.
]=] 0 [=[interface Input[Item]:
  function next(inout self: Self) -> Option[Item]
interface Iterator[Item]:
  function next(self: Self) -> Option[(Item, Self)]
interface Context[Value]:
  function provide(borrow self: Self) -> Value
  function close(take self: Self) -> Unit
function close(take self: Self) -> Result[Unit, Error]
function iter(self: Self) -> Cursor
next
interface Read[T]:
  function read(self: Self) -> T effects [identity]
Read one item.
interface Both[Value]:
  function read(self: Self) -> List[Value] effects []
  function ready(borrow self: Self) -> Bool
  function reset(inout self: Self) -> Unit
Both branches.
function read(self: Self) -> List[Value] effects []
Return one item.
read
ready
reset
Both
function next(inout self: Self) -> Option[Item]
]=])

repl([=[## Add one.
function inc(x: Int) -> Int:
    requires x >= 0  # bound
    requires (x <
        100)
    ensures result > x
    effects []
    return x + 1

:help inc
interface Counter:
    ## A positive count.
    function count(self: Self, x: Int) -> Int:
        requires x >= 0
        ensures result > x
        effects []

interface Meter extends Counter:
    function ready(self: Self) -> Bool

:help Meter
:help Meter.count
]=] 0 [=[function inc(x: Int) -> Int:
    requires x >= 0
    requires (x <
        100)
    ensures result > x
    effects []
Add one.
interface Meter:
  function count(self: Self, x: Int) -> Int effects []
  function ready(self: Self) -> Bool
function count(self: Self, x: Int) -> Int effects []
    requires x >= 0
    ensures result > x
A positive count.
]=])

repl([=[## A box.
struct Box[T]:
    ## Stored value.
    value: T
    ## Size.
    var size: Int = 1

## Delivery.
enum Parcel[T]:
    ## Arrived.
    Full(value: T)
    Empty

val box = Box(5)
:help Box
:help Box.size
:help box.size
:complete :help Box.
:help Parcel
:help Parcel.Full
type Crate = Box[Int]
:help Crate.value
type Shipment[T] = Parcel[List[T]]
:help Shipment.Full
:help Option.Some
:help Result.Err
:help FileError.InvalidUtf8
:help ProcessPipelineError.Stage
:help ProcessPipelineOutput.statuses
:complete Box.
:complete :help Crate.
:complete :help Shipment.
]=] 0 [=[struct Box[T]:
  value: T
  var size: Int
A box.
var size: Int
Size.
var size: Int
Size.
size
value
enum Parcel[T]:
  Full(value: T)
  Empty
Delivery.
Full(value: T)
Arrived.
value: Int
Stored value.
Full(value: List[T])
Arrived.
Some(value: T)
Err(error: E)
InvalidUtf8(offset: UInt[64])
Stage(index: UInt[64], cause: ProcessError)
statuses: List[ProcessStatus]
size
value
Empty
Full
]=])
