string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/match-places-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status output errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
file(WRITE "${dir}/probe.lsyn" [=[struct Row:
    var values: List[UInt[8]]
    var updates: Int = 0

function next_index(inout cursor: Int) -> Int:
    val previous = cursor
    cursor += 1
    return previous

function edit(inout row: Row, inout cursor: Int, stop: Bool):
    row.values[next_index(inout cursor)] = match stop:
        case true:
            return
        case false:
            row.updates += 1
            255

function subject() -> Bool:
    assert false
    return true

struct Bounds:
    var low: Int
    var high: Int
    invariant low <= high

function adjust(inout values: List[Int], fail: Bool) -> Result[Int, FileError]:
    values[0] += match fail:
        case true:
            val data = files.read_text("./not-here")?
            3
        case false:
            7
    return Ok(values[0])

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    var row = Row([8, 9])
    var cursor = 0
    edit(inout row, inout cursor, false)
    edit(inout row, inout cursor, true)
    assert row.values[0] == 255 and row.values[1] == 9
    assert row.updates == 1 and cursor == 2

    var rows = [row]
    rows[0].values[1] = match row.updates:
        case 1:
            rows[0].updates += 1
            42
        case _:
            0
    assert rows[0].values[1] == 42 and rows[0].updates == 2

    var array = Array::[Int, 2](6, 9)
    cursor = 0
    array[next_index(inout cursor)] += match next_index(inout cursor):
        case 1:
            3
        case _:
            10
    assert cursor == 2 and array[0] == 9 and array[1] == 9
    var bits: UInt[8] = 3
    bits <<= match true:
        case _:
            2 as UInt[16]
    assert bits == 12
    var text = "a"
    text += match cursor:
        case 2:
            "b"
        case _:
            "c"
    assert text == "ab"
    var values = [5]
    match adjust(inout values, true):
        case Err(_):
            assert values[0] == 5
        case Ok(_):
            return Ok(ExitStatus(3))

    var bounds = Bounds(1, 2)
    bounds.low = match args.length() > 0 and args[0] == "invalid":
        case false:
            2
        case _:
            3
    assert bounds.low == 2
    if args.length() > 0:
        row.values[2] += match subject():
            case _:
                0
    return Ok(ExitStatus(0))
]=])
function(places)
    run(0 "" "^$" ${ARGN})
    run(1 "" "E_INDEX" ${ARGN} bounds)
    run(1 "" "E_INVARIANT" ${ARGN} invalid)
endfunction()
foreach(mode start start-jit)
    places("${CLI}" "${mode}" probe.lsyn)
endforeach()
run(0 "" "^$" "${CLI}" build probe.lsyn "${dir}/probe")
places("${dir}/probe")

function(reject message body)
    file(WRITE "${dir}/reject.lsyn" "${body}\n")
    run(1 "" "${message}" "${CLI}" check reject.lsyn)
endfunction()
reject("E_ACCESS" [=[function invalid():
    var xs = [1]
    xs[0] = match true:
        case _:
            xs.append(2)
            3]=])
reject("E_ACCESS" [=[function pop(inout xs: List[Int]) -> Int:
    val item = xs[0]
    xs = []
    return item

function invalid():
    var xs = [1]
    xs[0] = match pop(inout xs):
        case _:
            3]=])
reject("E_MUTABILITY" [=[struct Box:
    n: Int
function invalid():
    var box = Box(1)
    box.n = match true:
        case _:
            2]=])
reject("E_TYPE" [=[function invalid():
    var xs = [1]
    xs[0] = match true:
        case _:
            false]=])
reject("E_TYPE" [=[function invalid():
    var n: UInt[8] = 1
    n <<= match true:
        case _:
            false]=])
reject("E_ACCESS" [=[function consume(take n: Int) -> Int:
    return n
function invalid():
    var n = 1
    n += match consume(take n):
        case _:
            1]=])
reject("E_MATCH" [=[function invalid(flag: Bool):
    var xs = [1]
    xs[0] = match flag:
        case true:
            2]=])
reject("E_MUST_USE" [=[struct Box:
    var pending: Result[Int, FileError]
function invalid():
    var box = Box(Ok(1))
    box.pending = match true:
        case _:
            Ok(2)
    ignore box.pending]=])

file(WRITE "${dir}/left" "12\n")
file(WRITE "${dir}/right" "-4\n")
file(WRITE "${dir}/empty" "")
file(WRITE "${dir}/bad" " \r\nwrong")
string(REPEAT "1\n" 256 repeated)
file(WRITE "${dir}/wrap" "${repeated}")
function(report)
    run(2 "Usage: telemetry LEFT RIGHT [--json]\n" "^$" ${ARGN})
    run(2 "Usage: telemetry LEFT RIGHT [--json]\n" "^$" ${ARGN} left right --unknown)
    run(2 "Usage: telemetry LEFT RIGHT [--json]\n" "^$" ${ARGN} left right --json extra)
    run(0 "Count: 2\nSum: 8\nMin: -4\nMax: 12\nMean: 8/2\n" "^$" ${ARGN} left right)
    run(0 "{\"count\":2,\"total\":8,\"minimum\":-4,\"maximum\":12,\"mean\":{\"numerator\":8,\"denominator\":2},\"sequence\":2}\n" "^$" ${ARGN} right left --json)
    run(0 "{\"count\":0,\"total\":0,\"minimum\":null,\"maximum\":null,\"mean\":null,\"sequence\":0}\n" "^$" ${ARGN} empty empty --json)
    run(0 "{\"count\":256,\"total\":256,\"minimum\":1,\"maximum\":1,\"mean\":{\"numerator\":256,\"denominator\":256},\"sequence\":0}\n" "^$" ${ARGN} wrap empty --json)
    run(2 "bad:2: invalid integer\n" "^$" ${ARGN} left bad)
    # The first worker's parse error now wins over a later read failure.
    run(2 "bad:2: invalid integer\n" "^$" ${ARGN} bad missing)
    run(1 "Cannot read missing\n" "^$" ${ARGN} missing bad)
    run(1 "Cannot read missing\n" "^$" ${ARGN} missing right)
    run(1 "Cannot read missing\n" "^$" ${ARGN} left missing)
    run(1 "Cannot read missing\n" "^$" ${ARGN} missing absent)
endfunction()
foreach(mode start start-jit)
    report("${CLI}" "${mode}" "${SOURCE}")
endforeach()
run(0 "" "^$" "${CLI}" build "${SOURCE}" "${dir}/report")
report("${dir}/report")
file(REMOVE_RECURSE "${dir}")
