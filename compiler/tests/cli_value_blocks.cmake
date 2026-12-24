string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/value-blocks-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status output errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
set(probe "${dir}/blocks.lang")
file(WRITE "${probe}" [=[function choose(score: Int) -> Text:
    return if score >= 80:
        "high"
    elif score >= 50:
        "medium"
    else:
        "low"

function step(inout n: Int, flag: Bool) -> Bool:
    n += 1
    return flag

function calc(inout n: Int, flag: Bool) -> UInt[8]:
    val result: UInt[8] = do:
        defer:
            n += 10
        if step(inout n, flag):
            do:
                val copy = 12
                if copy > 0:
                    255
                else:
                    5
        elif step(inout n, true):
            match n:
                case 2:
                    7
                case _:
                    8
        else:
            assert false
            4
    return result

function consume(value: Result[Int, Bool]) -> Bool:
    return match value:
        case Ok(n):
            n > 0
        case Err(_):
            false

function classify(value: Result[Int, Bool]) -> Int:
    return if consume(value):
        1
    else:
        2

function index(inout cursor: Int) -> Int:
    val i = cursor
    cursor += 1
    return i

function checked(ok: Bool) -> Result[Int, Bool]:
    if ok:
        return Ok(9)
    return Err(false)

function edit(inout xs: List[Int], inout cursor: Int, ok: Bool) -> Result[Unit, Bool]:
    xs[index(inout cursor)] += if cursor == 1:
        checked(ok)?
    else:
        assert false
        0
    return Ok(())

function scoped(flag: Bool) -> Result[Int, Bool]:
    return do:
        val a = 1
        if flag:
            if a == 1:
                Ok(7)
            else:
                Err(false)
        else:
            return Err(true)

function early(inout trace: Int, stop: Bool) -> Int:
    val result = do:
        defer:
            trace += 10
        if stop:
            return 42
        trace += 1
        trace
    return result

function skipping() -> Int:
    var n = 0
    var total = 0
    while n < 6:
        n += 1
        total += if n == 1:
            continue
        elif n > 3:
            break
        else:
            n
    return total

@entry
function main():
    assert choose(90) == "high"
    assert choose(66) == "medium"
    assert choose(12) == "low"
    var n = 0
    assert calc(inout n, false) == 7
    assert n == 12
    n = 0
    assert calc(inout n, true) == 255
    assert n == 11
    val valid: Result[Int, Bool] = Ok(7)
    assert classify(valid) == 1
    val error: Result[Int, Bool] = Err(true)
    assert classify(error) == 2
    var xs = [4, 20]
    var cursor = 0
    ignore edit(inout xs, inout cursor, false)
    assert cursor == 1
    assert xs == [4, 20]
    cursor = 0
    ignore edit(inout xs, inout cursor, true)
    assert cursor == 1
    assert xs == [13, 20]
    assert skipping() == 5
    var trace = 0
    assert early(inout trace, true) == 42
    assert trace == 10
    assert early(inout trace, false) == 11
    assert trace == 21
    val (label, amount) = if true:
        ("ok", 11)
    else:
        assert false
        ("bad", 10)
    assert label == "ok" and amount == 11
    var value = if false:
        1 // 0
    else:
        5
    value = do:
        val value = value + 1
        value
    assert value == 6
    ignore if value == 6:
        scoped(true)
    else:
        scoped(false)
    val result = match value:
        case 6:
            if value > 0:
                20
            else:
                30
        case _:
            do:
                40
    assert result == 20
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/app")
run(0 "" "^$" "${dir}/app")

function(reject code source)
    file(WRITE "${probe}" "${source}\n")
    run(1 "" "${code}" "${CLI}" check "${probe}")
endfunction()
reject("E_SYNTAX" [=[function bad(flag: Bool) -> Int:
    return if flag:
        1]=])
reject("E_SYNTAX" [=[function bad(flag: Bool) -> Int:
    return do:
        if flag:
            1]=])
reject("E_MATCH" [=[function bad(flag: Bool) -> Int:
    return if flag:
        7
        pass
    else:
        0]=])
reject("E_TYPE" [=[function bad() -> Int:
    return if 1:
        1
    else:
        0]=])
reject("E_TYPE" [=[function bad(flag: Bool):
    val v = if flag:
        1
    else:
        "x"]=])
reject("E_MATCH" [=[function bad(flag: Bool) -> Int:
    return if flag:
        match flag:
            case true:
                1
    else:
        0]=])
reject("E_ACCESS" [=[function bad(inout xs: List[Int]):
    xs[0] = if true:
        xs.append(5)
        1
    else:
        2]=])
reject("E_MUST_USE" [=[function take_result(x: Result[Int, Bool]) -> Bool:
    ignore x
    return true

function bad(flag: Bool, x: Result[Int, Bool]) -> Int:
    return match flag:
        case true if take_result(x):
            1
        case _:
            0]=])
file(WRITE "${probe}" [=[function guard() -> Bool:
    assert false, "guard ran before the index check"
    return true

@entry
function main():
    var xs = [7]
    xs[1] += if guard():
        1
    else:
        2
]=])
foreach(mode start start-jit)
    run(1 "" "E_INDEX" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/bounds")
run(1 "" "E_INDEX" "${dir}/bounds")
set(scores "${CMAKE_CURRENT_LIST_DIR}/../../examples/working/scores.lang")
function(check_scores)
    run(0 "Average (rounded down): 80 (high)\n" "^$" ${ARGN} 78 82)
    run(0 "Average (rounded down): 50 (medium)\n" "^$" ${ARGN} 0 100)
    run(0 "Average (rounded down): 49 (low)\n" "^$" ${ARGN} 49 50)
    run(2 "Invalid score: 101\n" "^$" ${ARGN} 89 101)
    run(2 "Invalid score: x\n" "^$" ${ARGN} x 2)
    run(2 "Usage: scores SCORE... (0..100)\n" "^$" ${ARGN})
endfunction()
foreach(mode start start-jit)
    check_scores("${CLI}" "${mode}" "${scores}")
endforeach()
run(0 "" "^$" "${CLI}" build "${scores}" "${dir}/scores")
check_scores("${dir}/scores")
file(REMOVE_RECURSE "${dir}")
