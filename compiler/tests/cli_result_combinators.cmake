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
file(WRITE "${dir}/probe.lang" [=[from std import result, option

function input(flag: Bool) -> Result[Int, Bool]:
    if flag:
        return Ok(3)
    return Err(false)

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
    var count = 0
    assert tick(inout count).map(n => n + 1).value_or_else(() => 0) == 2
    assert count == 1
    val absent: Option[Int] = None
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
        case _:
            return Ok(ExitStatus(2))
    match piped(false, "error"):
        case Err("error"):
            pass
        case _:
            return Ok(ExitStatus(3))
    return Ok(ExitStatus(0))
]=])
file(WRITE "${dir}/data" "present")
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" probe.lang)
endforeach()
run(0 "^$" "${CLI}" build probe.lang "${dir}/probe")
run(0 "^$" "${dir}/probe")
run(0 "^$" "${CLI}" build-bundle "${dir}/bundle" "probe=probe.lang")
run(0 "^$" "${dir}/bundle/run" probe)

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
    file(WRITE "${dir}/reject.lang" "from std import result\n${body}\n")
    run(1 "${message}" "${CLI}" check reject.lang)
endfunction()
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
    val r = result.run(() => Ok(first()? + second()?))
    return r.recover(_ => 1)]=])
reject("E_ARGUMENT" [=[function invalid(value: Result[Int, Bool]) -> Int:
    return value.recover(() => 1)]=])
reject("E_TYPE" [=[function invalid(value: Result[Int, Bool]) -> Int:
    return value.recover(_ => "wrong")]=])
reject("E_ARGUMENT" [=[function invalid() -> Bool:
    return "".is_empty(1)]=])
file(REMOVE_RECURSE "${dir}")
