string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/task-scope-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status output errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
set(probe "${dir}/tasks.lsyn")
file(WRITE "${dir}/a" "first")
file(WRITE "${dir}/b" "last")
string(ASCII 255 invalid)
file(WRITE "${dir}/binary" "ab${invalid}")
set(source [=[function square(value: Int[32]) -> Int[32]:
    return value * value

function plus(a: Int[32], b: Int[32]) -> Int[32]:
    return square(a) + b

function pair(a: Int[32], b: Int[32]) -> (Int[32], Int[32]):
    effects [suspend]
    val (first, second) = with val group = tasks.scope():
        val x = group.spawn(() => square(a))
        val y = group.spawn(() => plus(b = a, a = b))
        (group.join(x), group.join(y))
    return (first, second)

enum Issue:
    Invalid
    Other

function check(value: Int[32]) -> Result[Int[32], Issue]:
    if value == 0:
        return Err(Issue.Invalid)
    if value == 1:
        return Err(Issue.Other)
    return Ok(value * value)

function checked(a: Int[32], b: Int[32]) -> Result[Int[32], Issue]:
    val (left, right) = with val group = tasks.scope():
        val first = group.spawn(() => check(a))
        val second = group.spawn(() => check(b))
        (group.join(first)?, group.join(second)?)
    return Ok(left + right)

struct Pair:
    x: Int[32]
    y: Int[32]

function transform(borrow point: Pair) -> Pair:
    return Pair(x = point.y, y = point.x)

function is_positive(value: Int[32]) -> Bool:
    return value > 0

function demo(x: Int[32], y: Int[32]) -> (Int[32], Bool):
    val point = Pair(x = x, y = y)
    val (swapped, positive) = with val group = tasks.scope():
        val first = group.spawn(() => transform(point))
        val second = group.spawn(() => is_positive(x))
        (group.join(first), group.join(second))
    return (swapped.x, positive)

function nested(a: Int[32], b: Int[32]) -> (Int[32], Int[32]):
    effects [suspend]
    val result = with val group = tasks.scope():
        val first = group.spawn(() => square(a + b))
        val second = group.spawn(() => a * b + 1)
        (group.join(first), group.join(second))
    return result

function slow() -> Int[32]:
    var n: Int[32] = 0
    while n < 1000000:
        n += 1
    return n

function expensive() -> (Int[32], Int[32]):
    val results = with val group = tasks.scope():
        val first = group.spawn(() => slow())
        val second = group.spawn(() => square(4))
        (group.join(first), group.join(second))
    return results

]=])
file(WRITE "${probe}" "${source}")
foreach(mode run jit)
    run(0 "(49, 13)\n" "^$" "${CLI}" "${mode}" "${probe}" nested 3 4)
    run(0 "(8, true)\n" "^$" "${CLI}" "${mode}" "${probe}" demo 3 8)
    run(0 "(9, 28)\n" "^$" "${CLI}" "${mode}" "${probe}" pair 3 5)
    run(0 "Result[Int[32], Issue].Ok(value = 25)\n" "^$" "${CLI}" "${mode}" "${probe}" checked 3 4)
    run(0 "Result[Int[32], Issue].Err(error = Issue.Invalid)\n" "^$" "${CLI}" "${mode}" "${probe}" checked 0 50000)
    run(0 "Result[Int[32], Issue].Err(error = Issue.Other)\n" "^$" "${CLI}" "${mode}" "${probe}" checked 1 0)
    run(1 "" "E_OVERFLOW" "${CLI}" "${mode}" "${probe}" checked 50000 0)
    run(0 "(1000000, 16)\n" "^$" "${CLI}" "${mode}" "${probe}" expensive)
    run(1 "" "E_LIMIT.*execution step budget exhausted" "${CLI}" "${mode}" --steps 1000000 "${probe}" expensive)
endforeach()
run(0 "" "^$" "${CLI}" build-component "${probe}" pair "${dir}/pair-lib")
run(0 "(9, 28)\n" "^$" "${CLI}" run-component "${probe}" pair "${dir}/pair-lib" 3 5)
function(reject before after diagnostic)
    string(REPLACE "${before}" "${after}" invalid_source "${source}")
    file(WRITE "${probe}" "${invalid_source}")
    run(1 "" "${diagnostic}" "${CLI}" check "${probe}")
endfunction()
reject("return square(a) + b" "return helper(a) + b\n\nfunction helper(a: Int[32]) -> Int[32]:\n    ignore console.write_line(\"oops\")\n    return a" "E_TASK")
reject("effects [suspend]" "effects []" "E_EFFECT")
reject("return value * value" "ignore console.write_line(\"oops\")\n    return value * value" "E_TASK")
reject("function slow()" "function bad(v: Shared[Int]) -> Int:\n    return v.get()\nfunction leak(v: Shared[Int]) -> (Int, Int):\n    val result = with val g = tasks.scope():\n        val a = g.spawn(() => bad(v))\n        val b = g.spawn(() => bad(v))\n        (g.join(a), g.join(b))\n    return result\nfunction slow()" "E_TASK")
reject("a * b + 1" "a * square(first) + 1" "E_TASK")
reject("a * b + 1" "a * group.join(first)" "E_TASK")
reject("a * b + 1" "b + square(inout a)" "E_TASK")
reject("join(x), group.join(y)" "join(x)?, group.join(y)?" "E_TASK")

set(source [=[enum Issue:
    Invalid

function square(x: Int[32]) -> Int[32]:
    return x * x

function check(x: Int[32]) -> Result[Int[32], Issue]:
    if x == 0:
        return Err(Issue.Invalid)
    return Ok(x * x)

function mix(a: Int[32], b: Int[32]) -> Result[Int[32], Issue]:
    val (x, y, z) = with val group = tasks.scope():
        val first = group.spawn(() => square(2))
        val second = group.spawn(() => check(a)? + 1)
        val third = group.spawn(() => check(b * b))
        (group.join(first), group.join(second)?, group.join(third))
    match z:
        case Ok(v):
            return Ok(x + y + v)
        case Err(_):
            return Ok(x + y)

function probe(a: Int[32], b: Int[32]) -> Int[32]:
    return match mix(a, b):
        case Ok(v):
            v
        case Err(_):
            0

@entry
function main():
    assert probe(3, 0) == 14
    assert probe(3, 4) == 270
    assert probe(0, 50000) == 0
]=])
file(WRITE "${probe}" "${source}")
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/mixed")
run(0 "" "^$" "${dir}/mixed")
# A raw join observes the worker-local error. The outer check already
# returns Result, so the success path must not add another Result layer.
string(REPLACE "check(b * b)" "check(check(b)?)" flatten "${source}")
file(WRITE "${probe}" "${flatten}")
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/flatten")
run(0 "" "^$" "${dir}/flatten")
reject("check(a)? + 1" "(check(a)?, files.read_text(\"a\")?)" "E_PROPAGATE")
reject("join(first)," "join(first)?," "E_TASK")
reject("join(second)?, group.join(third)" "join(second), group.join(third)?" "E_MUST_USE")
reject("() => square(2)" "x => square(x)" "E_TASK")
reject("() => square(2)" "() => files.read_text(\"a\")" "E_MUST_USE")

set(source [=[function size(path: Text) -> Result[UInt[64], FileError]:
    val data = files.read_bytes(path)?
    return Ok(data.byte_length())

function constant() -> UInt[64]:
    return 17

function load(left: Text, right: Text) -> Result[Text, FileError]:
    effects [io, suspend]
    val (a, n, b, m) = with val group = tasks.scope():
        val first = group.spawn(() => files.read_text(left))
        val second = group.spawn(() => constant())
        val third = group.spawn(() => size(right))
        val fourth = group.spawn(() => (files.read_bytes("bin" + "ary")?).byte_length())
        (group.join(first)?, group.join(second), group.join(third)?, group.join(fourth)?)
    return Ok(f"{a} {n} {b} {m}")

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    match load(args[0], args[1]):
        case Ok(text):
            console.write_line(text)?
        case Err(FileError.InvalidUtf8(offset)):
            console.write_line(f"utf8 {offset}")?
        case Err(_):
            console.write_line("missing")?
    return Ok(ExitStatus(0))
]=])
file(WRITE "${probe}" "${source}")
function(mixed_reads)
    run(0 "first 17 4 3\n" "^$" ${ARGN} a b)
    run(0 "utf8 2\n" "^$" ${ARGN} binary missing)
    run(0 "missing\n" "^$" ${ARGN} a missing)
endfunction()
foreach(mode start start-jit)
    mixed_reads("${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/mixed-reads")
mixed_reads("${dir}/mixed-reads")
foreach(mode run jit)
    run(0 "Result[Text, FileError].Err(error = FileError.Unavailable)\n" "^$"
        "${CLI}" "${mode}" "${probe}" load a b)
endforeach()
reject("effects [io, suspend]" "effects [suspend]" "E_EFFECT")
reject("val data = files.read_bytes(path)?" "ignore files.write_text(path, \"x\")\n    val data = files.read_bytes(path)?" "E_TASK")
reject("return 17" "ignore process.capture(\"tool\", [], 100)\n    return 17" "E_TASK")

get_filename_component(examples "${SOURCE}" DIRECTORY)
set(sizes "${examples}/file_sizes.lsyn")
function(file_sizes)
    run(0 "a: 5 bytes\nbinary: 3 bytes\nTotal: 8 bytes\n" "^$" ${ARGN} a binary)
    run(1 "Cannot read input files\n" "^$" ${ARGN} a missing)
    run(2 "Usage: file_sizes LEFT RIGHT\n" "^$" ${ARGN} a)
endfunction()
foreach(mode start start-jit)
    file_sizes("${CLI}" "${mode}" "${sizes}")
endforeach()
run(0 "" "^$" "${CLI}" build "${sizes}" "${dir}/sizes")
file_sizes("${dir}/sizes")

function(primes)
    run(0 "Primes below 0: 0\n" "^$" ${ARGN} 0)
    run(0 "Primes below 3: 1\n" "^$" ${ARGN} 3)
    run(0 "Primes below 2000: 303\n" "^$" ${ARGN} 2000)
    run(2 "Usage: primes LIMIT (0..2000)\n" "^$" ${ARGN} 2001)
    run(2 "Usage: primes LIMIT (0..2000)\n" "^$" ${ARGN} -1)
endfunction()
foreach(mode start start-jit)
    primes("${CLI}" "${mode}" "${SOURCE}")
endforeach()
run(0 "" "^$" "${CLI}" build "${SOURCE}" "${dir}/primes")
primes("${dir}/primes")
# The first worker has two possible errors, the second has a third.
# Declaration order differs from both worker and inferred tag order.
get_filename_component(examples "${SOURCE}" DIRECTORY)
file(READ "${examples}/task_errors.lsyn" source)
file(WRITE "${probe}" "${source}")
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/errors")
run(0 "" "^$" "${dir}/errors")
reject("Input(error: Missing)" "Input(error: Missing)\n    Duplicate(error: Missing)" "E_PROPAGATE.*ambiguous error")
reject("Network(error: Offline)" "Network(error: Bool)" "E_PROPAGATE.*Offline")
file(WRITE "${probe}" "${source}" [=[
function chained(a: Bool, b: Bool, c: Bool) -> Result[Int, Failure]:
    val (left, right) = with val group = tasks.scope():
        val first = group.spawn(() => validate(lookup(a)? == 10 and b))
        val second = group.spawn(() => fetch(c))
        (group.join(first)?, group.join(second)?)
    return Ok(left + right)

function observe(a: Bool, b: Bool) -> Text:
    val (left, right) = with val group = tasks.scope():
        val first = group.spawn(() => lookup(a)? + validate(b)?)
        val second = group.spawn(() => fetch(true))
        (group.join(first), group.join(second))
    ignore right
    return match left:
        case Ok(n):
            f"{n}"
        case Err(Missing(reason)):
            reason.name
        case Err(Invalid(reason)):
            f"{reason.value}"

function sequential(ok: Bool) -> Result[Int, Failure]:
    val n: Int = ok |> (flag => lookup(flag))?
    return Ok(n + validate(ok)?)

assert observe(false, true) == "temperature"
assert observe(true, false) == "-5"
assert observe(true, true) == "30"
match chained(true, true, true):
    case Ok(n):
        assert n == 32
    case Err(_):
        assert false
match chained(false, true, true):
    case Err(Failure.Input(cause)):
        assert cause.name == "temperature"
    case _:
        assert false
match chained(true, false, false):
    case Err(Failure.Data(cause)):
        assert cause.value == -5
    case _:
        assert false
match sequential(false):
    case Err(Failure.Input(cause)):
        assert cause.name == "temperature"
    case _:
        assert false

function collect(ok: Bool) -> Result[Int, List[Failure]]:
    val (left, right) = with val group = tasks.scope():
        val first = group.spawn(() => lookup(ok))
        val second = group.spawn(() => fetch(false))
        (group.join(first)?, group.join(second)?)
    return Ok(left + right)

match collect(true):
    case Err([Failure.Network(reason)]):
        assert reason.service == "metrics"
    case _:
        assert false
match collect(false):
    case Err([Failure.Input(reason)]):
        assert reason.name == "temperature"
    case _:
        assert false

function existing(ok: Bool) -> Result[Int, List[Failure]]:
    if ok:
        return Ok(1)
    return Err([Failure.Input(Missing("first")), Failure.Data(Invalid(-2))])

function mixed_list(ok: Bool) -> Result[Int, List[Failure]]:
    val (left, right) = with val group = tasks.scope():
        val first = group.spawn(() => existing(ok))
        val second = group.spawn(() => fetch(false))
        (group.join(first)?, group.join(second)?)
    return Ok(left + right)

match mixed_list(false):
    case Err(errors):
        assert errors == [Failure.Input(Missing("first")), Failure.Data(Invalid(-2))]
    case Ok(_):
        assert false
match mixed_list(true):
    case Err(errors):
        assert errors == [Failure.Network(Offline("metrics"))]
    case Ok(_):
        assert false
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/contracts")
run(0 "" "^$" "${dir}/contracts")

# A script extends the group's inferred set with ConsoleError. Preserve
# the first error without exposing nested compiler-generated variants.
file(WRITE "${probe}" "${source}" [=[
val (x, y) = with val group = tasks.scope():
    val first = group.spawn(() => lookup(true)? + validate(false)?)
    val second = group.spawn(() => fetch(false))
    (group.join(first)?, group.join(second)?)
stdout.write_line(f"{x}/{y}")?
]=])
foreach(mode start start-jit)
    run(1 "" "Err[(]Invalid[)]" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/script")
run(1 "" "Err[(]Invalid[)]" "${dir}/script")
# Cancellation must reach a running loop, preserve the first error and
# leave a direct call and a subsequent group free of stale cancellation.
file(WRITE "${probe}" [=[enum Issue:
    Stop

function count(limit: UInt[64]) -> UInt[64]:
    var n: UInt[64] = 0
    while n < limit:
        n += 1
    return n

function check(limit: UInt[64]) -> Result[UInt[64], Issue]:
    if count(limit) > 0:
        return Err(Issue.Stop)
    return Ok(0)

function pair(delay: UInt[64], limit: UInt[64]) -> Result[UInt[64], Issue]:
    val (a, b) = with val group = tasks.scope():
        val first = group.spawn(() => check(delay))
        val second = group.spawn(() => count(limit))
        (group.join(first)?, group.join(second))
    return Ok(a + b)

@entry
function main():
    assert pair(100000, 1000000000000) == Err(Issue.Stop)
    assert count(17) == 17
    assert pair(0, 23) == Ok(23)
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build -O2 "${probe}" "${dir}/cancel")
run(0 "" "^$" "${dir}/cancel")
file(REMOVE_RECURSE "${dir}")
