string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/local-blocks-${id}")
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
file(WRITE "${probe}" [=[type Number = Result[Int, Bool]

function checked(n: Int) -> Result[Int, Bool]:
    if n < 0:
        return Err(false)
    return Ok(n)

function calc(n: Int, inout trace: Int) -> Int:
    ensures result > 0
    defer:
        trace += 100
    val part = do -> Result[Text, Bool]:
        defer:
            trace += 10
        trace += 1
        if n == 0:
            return Ok("empty")
        val x = checked(n)?
        Ok(f"got {x}")
    assert trace == 11
    return match part:
        case Ok("empty"):
            1
        case Ok("got 3"):
            2
        case Ok(_):
            3
        case Err(_):
            4

function nested(n: Int) -> Int:
    val outer = do -> Int:
        val inner = do -> Number:
            val x = checked(n)?
            if x == 0:
                return Ok(10)
            Ok(x)
        val y = match inner:
            case Ok(v):
                v
            case Err(_):
                return 100
        y + 1
    return outer + 1

function forwarded(n: Int) -> Result[Int, Text]:
    val local = do -> Number:
        val x = checked(n)?
        Ok(x + 2)
    return match local:
        case Ok(v):
            Ok(v)
        case Err(_):
            Err("bad")

function next(inout n: Int) -> Int:
    val i = n
    n += 1
    return i

function prepared() -> Int:
    var xs = [4, 8]
    var cursor = 0
    var log = 0
    xs[next(inout cursor)] += do -> Int:
        defer:
            log += 1
        return 3
    assert cursor == 1
    assert log == 1
    return xs[0]

function nested_defer(inout trace: Int):
    defer:
        val number = do -> Int:
            defer:
                trace += 2
            return 5
        trace += number
    trace += 1

function loops() -> Int:
    var total = 0
    for value in [4, 8]:
        total += do -> Int:
            var i = 0
            while i < 10:
                i += 1
                if i < 2:
                    continue
                break
            value + i
    return total

function branch(flag: Bool) -> Int:
    return if flag:
        do -> Int:
            return 7
    else:
        11

function generic[T](x: T) -> T:
    return do -> T:
        return x

function outer_pending(pending: Number) -> Int:
    val x = do -> Int:
        return 8
    ignore pending
    return x

function deferred_view(inout n: Int):
    val values = [10, 20]
    val a = do -> Int:
        match values:
            case [_, *rest]:
                defer:
                    n += rest[0]
                return 1
            case _:
                return 2
    n += a

function deferred_error(inout n: Int, x: Int) -> Int:
    val values = [10, 20]
    val part = do -> Number:
        match values:
            case [_, *rest]:
                defer:
                    n += rest[0]
                val y = checked(x)?
                Ok(y + 1)
            case _:
                Err(true)
    return match part:
        case Ok(v):
            v
        case Err(_):
            -1

function function_exit(inout trace: Int) -> Int:
    val values = [10, 20]
    match values:
        case [_, *rest]:
            defer:
                trace += rest[0]
            return 7
        case _:
            return 0

function count(xs: List[Result[Int, Bool]]) -> Int:
    var n = 0
    for x in xs:
        val one = do -> Int:
            return 1
        ignore x
        n += one
    return n

function step(inout n: Int):
    do -> Unit:
        defer:
            n += 3
        return
    n += 1

@entry
function main():
    var n = 0
    step(inout n)
    assert n == 4
    val x = do -> Int:
        do -> Int:
            do -> Int:
                return 42
    assert x == 42
    val xs: List[Result[Int, Bool]] = [Ok(2), Err(true)]
    assert count(xs) == 2
    var trace = 0
    assert calc(-1, inout trace) == 4
    assert trace == 111
    trace = 0
    assert calc(0, inout trace) == 1
    assert trace == 111
    trace = 0
    assert calc(3, inout trace) == 2
    assert trace == 111
    assert nested(-1) == 101
    assert nested(0) == 12
    assert nested(6) == 8
    assert prepared() == 7
    trace = 0
    nested_defer(inout trace)
    assert trace == 8
    trace = 0
    deferred_view(inout trace)
    assert trace == 21
    assert deferred_error(inout trace, -1) == -1
    assert trace == 41
    assert deferred_error(inout trace, 2) == 3
    assert trace == 61
    assert function_exit(inout trace) == 7
    assert trace == 81
    assert loops() == 16
    assert branch(true) == 7 and branch(false) == 11
    assert generic("abc") == "abc"
    assert outer_pending(checked(-1)) == 8
    match forwarded(-1):
        case Err("bad"):
            pass
        case _:
            assert false
    ignore do -> Number:
        checked(-1)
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
reject("E_CONTROL" [=[function bad():
    while true:
        ignore do -> Int:
            break
            0]=])
reject("E_CONTROL" [=[function bad():
    while true:
        ignore do -> Int:
            continue
            0]=])
reject("E_TYPE" [=[function bad():
    ignore do -> Result[Int, Bool]:
        7]=])
reject("E_TYPE" [=[function bad():
    ignore do -> Bool:
        return 1]=])
reject("E_MATCH" [=[function bad():
    ignore do -> Int:
        pass]=])
reject("E_PROPAGATE.*nearest do block.*Int" [=[function bad(x: Result[Int, Bool]) -> Result[Int, Bool]:
    val y = do -> Int:
        x?
    return Ok(y)]=])
reject("E_PROPAGATE" [=[function bad(x: Result[Int, Bool]):
    ignore do -> Result[Int, Text]:
        Ok(x?)]=])
reject("E_MUST_USE" [=[function bad():
    do -> Result[Int, Bool]:
        Err(false)]=])
reject("E_MUST_USE" [=[function bad(x: Result[Int, Bool]):
    ignore do -> Int:
        val lost = x
        return 4]=])
reject("E_MUST_USE" [=[function bad(xs: List[Result[Int, Bool]]):
    ignore do -> Int:
        for x in xs:
            ignore x
            return 1
        0]=])
reject("E_MOVE" [=[function consume(take n: Int) -> Int:
    return n

function bad(n: Int) -> Int:
    val y = do -> Int:
        return consume(take n)
    return n + y]=])
reject("E_ACCESS" [=[function bad(inout xs: List[Int]):
    xs[0] = do -> Int:
        xs.append(1)
        return 4]=])
reject("E_EFFECT" [=[function bad():
    effects []
    ignore do -> Int:
        ignore console.write_line("hi")
        return 0]=])
file(REMOVE_RECURSE "${dir}")
