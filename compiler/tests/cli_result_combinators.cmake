string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/result-combinators-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 20)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
file(WRITE "${dir}/probe.lsyn" [=[from std import result, option, iter, list

function input(flag: Bool) -> Result[Int, Bool]:
    if flag:
        return Ok(3)
    return Err(false)

function optional_input(flag: Bool) -> Option[Int]:
    return Some(input(flag).ok()? + 1)

const SUCCESS = input(true).ok()
const FAILURE = input(false).err()

function forbidden(error: Bool) -> Text:
    effects []
    assert false
    return "unreachable"

function mapped(flag: Bool, message: Text) -> Result[Int, Text]:
    val value = input(flag).map_error(_ => message)?
    return Ok(value + 1)

function piped(flag: Bool, message: Text) -> Result[Int, Text]:
    val value = (
        flag
        |> input
        |> result.map_error(it, _ => message)?
    )
    return Ok(value + 1)

function describe(n: Int) -> Result[Text, Bool]:
    effects []
    if n > 10:
        return Err(true)
    return Ok(f"value={n}")

function chain(flag: Bool, offset: Int) -> Result[Text, Bool]:
    effects []
    return (
        input(flag)
        |> result.map(it, n => n + offset)
        |> result.and_then(it, describe)
    )

function never(n: Int) -> Result[Int, Bool]:
    effects []
    assert false
    return Ok(n)

function first(flag: Bool) -> Result[Int, Bool]:
    if flag:
        return Err(false)
    return Ok(1)

function second(flag: Bool) -> Result[Int, Text]:
    if flag:
        return Err("second")
    return Ok(2)

function combined(a: Bool, b: Bool) -> Int:
    val r = result.run(() => Ok(first(a)? + second(b)?))
    match r:
        case Ok(sum):
            return sum
        case Err(Bool(flag)):
            assert not flag
            return -1
        case Err(Text(message)):
            assert message == "second"
            return -2

function boundary(flag: Bool) -> Int:
    effects []
    val r = result.run(() => Ok(input(flag)? + 11))
    return r.recover(_ => 5)

function read(path: Text) -> Text:
    val r = result.run(() => files.read_text(path))
    return r.recover(_ => "missing")

function apply[T, U](value: T, f: (T) -> U effects []) -> U:
    return f(value)

function label(n: Int) -> Option[Text]:
    effects []
    if n < 0:
        return None
    return Some(f"label={n}")

function positive(n: Int) -> Bool:
    effects []
    return n > 0

function choose_predicate(inout count: Int) -> (Int) -> Bool effects []:
    count += 1
    return positive

function accepted(outcome: Result[Int, Text]) -> Bool:
    effects []
    return outcome.ok().is_some_and(n => n > 0)

function keep(item: Option[Result[Int, Text]]) -> Option[Result[Int, Text]]:
    return item.filter(accepted)

function keep_at_least(item: Option[Int], minimum: Int) -> Option[Int]:
    return item.filter(n => n >= minimum)

const PRESENT = Some(false).is_some()
const KEPT = Some(2).filter(positive)
const REJECTED = Some(0).is_some_and(positive)

function lookup(item: Option[Int], offset: Int) -> Text:
    return (
        item
        |> option.map(it, n => n + offset)
        |> option.and_then(it, label)
        |> option.or_else(it, () => Some("missing"))
        |> option.value_or_else(it, () => "unexpected")
    )

function tick(inout count: Int) -> Option[Int]:
    count += 1
    return Some(count)

function require_pair(left: Option[Int], right: Option[Int], name: Text) -> Result[Int, Text]:
    val a = left |> option.ok_or(it, "left")?
    val b = right |> option.ok_or_else(it, () => f"right={name}")?
    return Ok(a + b)

function error_code(inout count: Int) -> Int:
    count += 1
    return count

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    val outcomes: List[Result[Int, Text]] = [Ok(0), Err("bad"), Ok(3)]
    assert list.collect(iter.filter_map(outcomes, result.ok)) == [0, 3]
    assert list.collect(iter.filter_map(outcomes, result.err)) == ["bad"]
    assert SUCCESS == Some(3)
    assert FAILURE == Some(false)
    assert input(true).err() == None
    assert input(false).ok() == None
    assert optional_input(true) == Some(4)
    assert optional_input(false) == None
    assert (input(true) |> result.ok) == Some(3)
    assert (input(false) |> result.err) == Some(false)
    val no_value: Result[Option[Int], Text] = Ok(None)
    assert no_value.ok() == Some(None)
    val no_reason: Result[Int, Option[Text]] = Err(None)
    assert no_reason.err() == Some(None)
    val inner: Result[Result[Int, Text], Bool] = Ok(Err("inner"))
    match inner.ok():
        case Some(Err("inner")):
            pass
        case _:
            assert false
    val cause: Result[Bool, Result[Int, Text]] = Err(Ok(0))
    match cause.err():
        case Some(Ok(0)):
            pass
        case _:
            assert false
    assert combined(false, false) == 3
    assert combined(true, true) == -1
    assert combined(false, true) == -2
    var count = 0
    assert tick(inout count).map(n => n + 1).value_or_else(() => 0) == 2
    assert count == 1
    val absent: Option[Int] = None
    val predicate_option: Option[(Int) -> Bool effects []] = Some(positive)
    assert predicate_option.is_some() and not predicate_option.is_none()
    assert PRESENT and not Some("").is_none()
    assert absent.is_none() and not absent.is_some()
    val nested: Option[Option[Int]] = Some(None)
    assert (nested |> option.is_some(it)) and not option.is_none(nested)
    assert no_value.is_ok() and not no_value.is_err()
    assert no_reason.is_err() and not no_reason.is_ok()
    assert result.is_ok(inner) and (cause |> result.is_err(it))
    var variant_calls = 0
    assert tick(inout variant_calls).is_some() and variant_calls == 1
    assert tick(inout variant_calls).ok_or("missing").is_ok() and variant_calls == 2
    assert KEPT == Some(2) and not REJECTED
    assert keep_at_least(Some(0), 0) == Some(0)
    assert keep_at_least(Some(-1), 0) == None
    assert absent.filter(n => n // 0 > 0) == None
    assert not absent.is_some_and(n => n // 0 > 0)
    assert Some("").filter(s => s.is_empty()) == Some("")
    assert Some(false).is_some_and(b => not b)
    assert (Some(7) |> option.filter(it, positive) |> option.is_some_and(it, n => n == 7))
    assert (Some(0) |> option.filter(it, positive)) == None
    var probes = 0
    assert tick(inout probes).filter(positive).is_some_and(positive)
    assert probes == 1
    assert absent.filter(choose_predicate(inout probes)) == None
    assert probes == 2
    assert not absent.is_some_and(choose_predicate(inout probes))
    assert probes == 3
    match keep(Some(Ok(5))):
        case Some(Ok(5)):
            pass
        case _:
            assert false
    match keep(Some(Err("bad"))):
        case None:
            pass
        case _:
            assert false
    val absent_item: Option[Option[Int]] = Some(None)
    assert absent_item.filter(item => item == None) == Some(None)
    var calls = 0
    assert tick(inout calls).value_or(error_code(inout calls)) == 1
    assert calls == 2
    assert input(true).value_or(error_code(inout calls)) == 3
    assert calls == 3
    assert input(false).value_or(error_code(inout calls)) == 4
    assert calls == 4
    assert Some("").value_or("other") == ""
    assert Some(0).value_or(9) == 0
    assert nested.value_or(Some(2)) == None
    val callback: Option[() -> Int effects []] = None
    assert callback.value_or(() => 5)() == 5
    val zero: Result[Int, Text] = Ok(0)
    assert zero.value_or(17) == 0
    assert (absent |> option.value_or(it, 7)) == 7
    assert (input(false) |> result.value_or(it, 8)) == 8
    val missing: Option[List[Text]] = None
    assert missing.value_or([]).length() == 0
    assert tick(inout count).ok_or(error_code(inout count)).recover(_ => -1) == 2
    assert count == 3
    assert Some(0).ok_or_else(() => 1 // 0).recover(_ => -1) == 0
    assert absent.ok_or_else(() => 17).recover(e => e + 1) == 18
    assert require_pair(Some(2), Some(3), "x").recover(_ => -1) == 5
    match require_pair(absent, absent, "x"):
        case Err("left"):
            pass
        case _:
            assert false
    match require_pair(Some(0), absent, "x"):
        case Err("right=x"):
            pass
        case _:
            assert false
    assert absent.map(n => n // 0).and_then(n => Some(n // 0)).value_or_else(() => 7) == 7
    assert Some(0).or_else(() => Some(1 // 0)).value_or_else(() => 2 // 0) == 0
    assert Some("").value_or_else(() => "missing") == ""
    assert absent.or_else(() => None).value_or_else(() => 5) == 5
    assert lookup(Some(2), 3) == "label=5"
    assert lookup(Some(2), -4) == "missing"
    assert lookup(absent, 4) == "missing"
    match Some(-1).map(label):
        case Some(None):
            pass
        case _:
            assert false
    assert args.is_empty()
    assert "".is_empty() and not "a".is_empty()
    assert "".encode_utf8().is_empty()
    val array: Array[Int, 0] = Array()
    assert array.is_empty()
    assert input(true).map(n => n ** 2).recover(_ => 0) == 9
    assert input(true).and_then(n => Ok(n + 1)).recover(_ => 0) == 4
    assert input(false).map(n => n // 0).and_then(never).recover(_ => 42) == 42
    assert chain(true, 5).recover(_ => "bad") == "value=8"
    match chain(false, 20):
        case Err(false):
            pass
        case _:
            assert false
    match chain(true, 20):
        case Err(true):
            pass
        case _:
            assert false
    match input(true).map(describe):
        case Ok(Ok("value=3")):
            pass
        case _:
            assert false
    assert boundary(true) == 14 and boundary(false) == 5
    assert read("data") == "present"
    assert read("absent") == "missing"
    val callback_result = apply(12, n => f"{n}")
    assert callback_result == "12"
    assert input(true).map_error(forbidden).recover(_ => 99) == 3
    assert result.recover(input(false), _ => 41) == 41
    assert result.or_else(input(false), _ => mapped(true, "ok")).recover(_ => 0) == 4
    assert input(false).or_else(_ => Err("fail")).recover(_ => 12) == 12
    match mapped(false, "bad"):
        case Err("bad"):
            pass
        case Ok(_) | Err(_):
            return Ok(ExitStatus(2))
    match piped(false, "error"):
        case Err("error"):
            pass
        case Ok(_) | Err(_):
            return Ok(ExitStatus(3))
    return Ok(ExitStatus(0))
]=])
file(WRITE "${dir}/data" "present")
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" probe.lsyn)
endforeach()
run(0 "^$" "${CLI}" build probe.lsyn "${dir}/probe")
run(0 "^$" "${dir}/probe")
run(0 "^$" "${CLI}" build-bundle "${dir}/bundle" "probe=probe.lsyn")
run(0 "^$" "${dir}/bundle/run" probe)

# A last-use payload pays once even through nested single-field constructors.
foreach(body "Option[Option[Text]] = Some(Some(\"abcd\"))"
             "Result[Text, Int] = Ok(\"abcd\")"
             "Result[Int, Bytes] = Err(b\"abcd\")")
    file(WRITE "${dir}/wrap.lsyn" "val wrapped: ${body}\nignore wrapped\n")
    foreach(mode start start-jit)
        run(0 "^$" "${CLI}" "${mode}" --blob-live-bytes 4 wrap.lsyn)
        run(1 "E_LIMIT" "${CLI}" "${mode}" --blob-live-bytes 3 wrap.lsyn)
    endforeach()
    run(0 "^$" "${CLI}" build -O2 --blob-live-bytes 4 wrap.lsyn "${dir}/wrap")
    run(0 "^$" "${dir}/wrap")
endforeach()
file(WRITE "${dir}/alias.lsyn" [=[val source = "abcd"
val item = Some(source)
assert source.byte_length() == 4
ignore item
]=])
foreach(mode start start-jit)
    run(1 "E_LIMIT" "${CLI}" "${mode}" --blob-live-bytes 4 alias.lsyn)
    run(0 "^$" "${CLI}" "${mode}" --blob-live-bytes 8 alias.lsyn)
endforeach()
run(0 "^$" "${CLI}" build -O2 --blob-live-bytes 4 alias.lsyn "${dir}/alias")
run(1 "E_LIMIT" "${dir}/alias")

# Only the second field dies at construction. The first is still used.
file(WRITE "${dir}/partial.lsyn" [=[struct Pair:
    first: Text
    second: Text

val left = "ab"
val pair = Pair(left, "cde")
assert left.byte_length() == 2
ignore pair
]=])
file(WRITE "${dir}/twice.lsyn" [=[val left = "ab"
val both = (left, left)
ignore both
]=])
file(WRITE "${dir}/branch.lsyn" [=[function branch(flag: Bool) -> Text:
    val input = "hello"
    val wrapped = Some(input)
    if flag:
        return input
    return wrapped.value_or("missing")
assert branch(true) == "hello"
assert branch(false) == "hello"
]=])
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" branch.lsyn)
    run(1 "E_LIMIT" "${CLI}" "${mode}" --blob-live-bytes 6 partial.lsyn)
    run(0 "^$" "${CLI}" "${mode}" --blob-live-bytes 7 partial.lsyn)
    run(1 "E_LIMIT" "${CLI}" "${mode}" --blob-live-bytes 5 twice.lsyn)
endforeach()
run(0 "^$" "${CLI}" build -O2 branch.lsyn "${dir}/branch")
run(0 "^$" "${dir}/branch")
run(0 "^$" "${CLI}" build -O2 --blob-live-bytes 6 partial.lsyn "${dir}/partial")
run(1 "E_LIMIT" "${dir}/partial")
run(0 "^$" "${CLI}" build -O2 --blob-live-bytes 7 partial.lsyn "${dir}/partial")
run(0 "^$" "${dir}/partial")

# Drop unselected owners before another allocation, without losing an
# alias of the selected value or a product needed by a later branch.
file(WRITE "${dir}/project.lsyn" [=[struct Pair:
    first: Text
    second: Text

function piece() -> Text:
    val pair = Pair("abcdef", "xy")
    val kept = pair.second
    val next = "123456"
    assert next.byte_length() == 6
    return kept

enum Entry:
    Empty
    Both(left: Text, right: Text)

function duplicate() -> Text:
    val input = "xy"
    val tuple = (input, input)
    val (_, kept) = tuple
    val next = "1234"
    assert next.byte_length() == 4
    return kept

function select(flag: Bool) -> Text:
    val pair = ("aa", "bb")
    val (first, _) = pair
    if flag:
        val (_, second) = pair
        return second
    return first

function from_enum() -> Text:
    val e = Entry.Both("abcdef", "xy")
    match e:
        case Entry.Both(_, kept):
            val next = "123456"
            assert next.byte_length() == 6
            return kept
        case Entry.Empty:
            return ""

function mixed() -> Text:
    val item = (["abc"], 1000000000000000000000000, Some("xy"))
    val (_, _, kept) = item
    return kept.value_or("")

function number() -> UInt[64]:
    val pair = ("abcdefgh", 42 as UInt[64])
    val (_, kept) = pair
    val next = "12345678"
    assert next.byte_length() == 8
    return kept

]=])
foreach(probe "piece() == \"xy\"" "from_enum() == \"xy\"" "duplicate() == \"xy\"" "number() == 42")
    file(READ "${dir}/project.lsyn" definitions)
    file(WRITE "${dir}/one.lsyn" "${definitions}assert ${probe}\n")
    foreach(mode start start-jit)
        run(0 "^$" "${CLI}" "${mode}" --blob-live-bytes 8 one.lsyn)
    endforeach()
    run(0 "^$" "${CLI}" build -O2 --blob-live-bytes 8 one.lsyn "${dir}/one")
    run(0 "^$" "${dir}/one")
endforeach()
file(APPEND "${dir}/project.lsyn" [=[assert select(true) == "bb"
assert select(false) == "aa"
assert mixed() == "xy"
]=])
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" project.lsyn)
endforeach()
run(0 "^$" "${CLI}" build -O2 project.lsyn "${dir}/project")
run(0 "^$" "${dir}/project")

function(check_pipeline)
    execute_process(COMMAND ${ARGN} " 12 " oops -4 5 RESULT_VARIABLE status OUTPUT_VARIABLE out
        ERROR_VARIABLE err WORKING_DIRECTORY "${dir}" TIMEOUT 20)
    if(NOT status STREQUAL "2" OR NOT err STREQUAL "" OR NOT out STREQUAL
        "Invalid integer: oops\nNegative reading: -4\nSum: 17, rejected: 2\n")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} did not isolate failures: ${status}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
foreach(mode start start-jit)
    check_pipeline("${CLI}" "${mode}" "${SOURCE}")
endforeach()
run(0 "^$" "${CLI}" build "${SOURCE}" "${dir}/readings")
check_pipeline("${dir}/readings")

function(reject message body)
    file(WRITE "${dir}/reject.lsyn" "from std import result\n${body}\n")
    run(1 "${message}" "${CLI}" check reject.lsyn)
endfunction()
reject("E_INFER" [=[assert None.is_none()]=])
reject("E_INFER" [=[assert Ok(0).is_ok()]=])
reject("E_INFER" [=[assert Err(false).is_err()]=])
reject("E_MUST_USE" [=[function invalid(item: Option[Result[Int, Text]]) -> Bool:
    return item.is_some_and(value => true)]=])
reject("E_MUST_USE" [=[function invalid(item: Option[Result[Int, Text]]):
    val lost = item.filter(value => value.ok() != None)]=])
reject("E_TYPE" [=[function invalid(item: Option[Int]) -> Option[Int]:
    return item.filter(n => n + 1)]=])
reject("E_TYPE" [=[function invalid(item: Option[Int]) -> Bool:
    return item.is_some_and(n => Some(n))]=])
reject("E_EFFECT" [=[function invalid(item: Option[Text]) -> Option[Text]:
    return item.filter(path => files.read_text(path).ok() != None)]=])
reject("E_MUST_USE" [=[function invalid(item: Result[Result[Int, Text], Bool]):
    val lost = item.ok()]=])
reject("E_MUST_USE" [=[function invalid(item: Result[Int, Result[Bool, Text]]):
    val lost = item.err()]=])
reject("E_MUST_USE" [=[function invalid(item: Option[Int]):
    item.ok_or("lost")]=])
reject("E_MUST_USE" [=[function invalid(item: Option[Int]):
    item.ok_or_else(() => "lost")]=])
reject("E_TYPE" [=[function invalid(item: Option[Int]) -> Result[Int, Bool]:
    return item.ok_or("wrong")]=])
reject("E_EFFECT" [=[function invalid(item: Option[Int]) -> Result[Int, Result[Text, FileError]]:
    return item.ok_or_else(() => files.read_text("path"))]=])
reject("E_TYPE" [=[function invalid(item: Option[Int]) -> Option[Int]:
    return item.and_then(n => n + 1)]=])
reject("E_TYPE" [=[function invalid(item: Option[Int]) -> Int:
    return item.value_or_else(() => "wrong")]=])
reject("E_TYPE" [=[function invalid(item: Option[Int]) -> Int:
    return item.value_or("wrong")]=])
reject("E_TYPE" [=[function invalid(item: Result[Int, Text]) -> Int:
    return item.value_or("wrong")]=])
reject("E_EFFECT" [=[function invalid(item: Option[Text]) -> Option[Result[Text, FileError]]:
    return item.map(path => files.read_text(path))]=])
reject("E_MUST_USE" [=[function invalid(r: Result[Int, Bool]):
    r.map(n => n + 1)]=])
reject("E_MUST_USE" [=[function invalid(r: Result[Int, Bool]):
    r.and_then(n => Ok(n + 1))]=])
reject("E_TYPE" [=[function invalid(r: Result[Int, Bool]) -> Result[Int, Bool]:
    return r.and_then(n => n + 1)]=])
reject("E_TYPE" [=[function invalid(r: Result[Int, Bool]) -> Result[Int, Bool]:
    return r.and_then(n => Err("wrong"))]=])
reject("E_EFFECT" [=[function invalid(r: Result[Text, FileError]) -> Result[Text, FileError]:
    return r.and_then(path => files.read_text(path))]=])
reject("E_EFFECT" [=[function invalid(path: Text) -> Result[Text, FileError]:
    effects []
    return result.run(() => files.read_text(path))]=])
reject("E_MUST_USE" [=[function invalid(value: Result[Int, Bool]):
    value.map_error(_ => "bad")]=])
reject("E_PROPAGATE" [=[function first() -> Result[Int, Bool]:
    return Ok(1)
function second() -> Result[Int, Text]:
    return Ok(2)
function invalid() -> Int:
    val r: Result[Int, Bool] = result.run(() => Ok(first()? + second()?))
    return r.recover(_ => 1)]=])
reject("E_ARGUMENT" [=[function invalid(value: Result[Int, Bool]) -> Int:
    return value.recover(() => 1)]=])
reject("E_TYPE" [=[function invalid(value: Result[Int, Bool]) -> Int:
    return value.recover(_ => "wrong")]=])
reject("E_ARGUMENT" [=[function invalid() -> Bool:
    return "".is_empty(1)]=])
file(REMOVE_RECURSE "${dir}")
