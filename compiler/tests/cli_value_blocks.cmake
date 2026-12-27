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
# Compare results and read counts across EOF, early exits and failures.
set(loop_probe "${CMAKE_CURRENT_LIST_DIR}/fixtures/while_case.lsyn")
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${loop_probe}")
endforeach()
run(0 "" "^$" "${CLI}" build -O2 "${loop_probe}" "${dir}/while_case")
run(0 "" "^$" "${dir}/while_case")

set(probe "${dir}/blocks.lsyn")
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

function probe(inout count: Int, item: Option[Int]) -> Option[Int]:
    count += 1
    return item

function pick(inout count: Int, first: Option[Int], second: Option[Int]) -> UInt[8]:
    return if count < 0:
        255
    elif case Some(n) = probe(inout count, first):
        if n == 1:
            1
        else:
            2
    elif case Some(n) = probe(inout count, second):
        3
    elif count == 2:
        4
    else:
        5

function checked_case(item: Result[Option[Int], Text]) -> Result[Int, Text]:
    if case Some(n) = item?:
        return Ok(n)
    return Ok(0)

const ANSWER = if case Some(n) = Some(41):
    n + 1
else:
    0

function conditional():
    assert ANSWER == 42
    var calls = 0
    assert pick(inout calls, Some(1), Some(2)) == 1
    assert calls == 1
    calls = 0
    assert pick(inout calls, None, Some(2)) == 3
    assert calls == 2
    calls = 0
    assert pick(inout calls, None, None) == 4
    assert calls == 2
    calls = -1
    assert pick(inout calls, Some(1), None) == 255
    assert calls == -1
    val n = 7
    if case Some((n, 2)) = Some((1, 2)):
        assert n == 1
    else:
        assert false
    assert n == 7
    if case [1, *_] = [2, 3]:
        assert false
    val choice = if case 1 | 2 = 2:
        "yes"
    else:
        "no"
    assert choice == "yes"
    assert checked_case(Ok(Some(4))) == Ok(4)
    assert checked_case(Ok(None)) == Ok(0)
    assert checked_case(Err("err")) == Err("err")

function loop_sum(inout i: Int, stop: Int) -> Int:
    var total = 0
    var cleanups = 0
    while case Some(n) = next(inout i):
        defer:
            cleanups += 1
        if n == stop:
            break
        if n == 2:
            continue
        total += n
    return total * 10 + cleanups

function next(inout i: Int) -> Option[Int]:
    i += 1
    if i > 4:
        return None
    return Some(i)

function loop_result(item: Option[Result[Int, Text]]) -> Result[Int, Text]:
    while case Some(result) = item:
        return Ok(result?)
    return Ok(0)

enum Event:
    Data(item: Result[Int, Text])
    End

function event_value(event: Event) -> Result[Int, Text]:
    while case Event.Data(item) = event:
        return Ok(item?)
    return Ok(0)

function handle_once(item: Result[Int, Text]):
    while true:
        ignore item
        break

function loops():
    handle_once(Err("fail"))
    assert event_value(Event.End) == Ok(0)
    assert event_value(Event.Data(Err("bad"))) == Err("bad")
    var i = 0
    assert loop_sum(inout i, 4) == 44
    assert i == 4
    i = 0
    assert loop_sum(inout i, 6) == 84
    assert i == 5
    assert loop_result(None) == Ok(0)
    assert loop_result(Some(Ok(7))) == Ok(7)
    assert loop_result(Some(Err("fail"))) == Err("fail")
    while case (a, b) = (4, 5):
        assert a + b == 9
        break
    var items = [1, 2, 3]
    var total = 0
    while case [head, *_] = items:
        total += head
        items = items[1:]
    assert total == 6

@entry
function main():
    loops()
    conditional()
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
reject("E_MUST_USE" [=[function bad(item: Result[Int, Text], skip: Bool):
    while true:
        if skip:
            break
        ignore item
        break]=])
reject("E_MUST_USE" [=[function bad(item: Result[Int, Text], flag: Bool):
    while flag:
        ignore item
        break]=])
reject("E_MUST_USE" [=[enum Event:
    Data(item: Result[Int, Text])
    Failed(item: Result[Int, Text])
function bad(event: Event):
    while case Event.Data(item) = event:
        ignore item
        break]=])
reject("E_MUST_USE" [=[function bad(item: Result[Int, Text]):
    while case Ok(n) = item:
        break]=])
reject("E_MUST_USE" [=[function bad(item: Option[Result[Int, Text]]):
    while case Some(Ok(n)) = item:
        break]=])
reject("E_NAME" [=[function bad(item: Option[Int]):
    while case Some(n) = item:
        break
    ignore n]=])
reject("E_SYNTAX" [=[function bad(item: Option[Int]):
    while case Some(n) == item:
        break]=])
reject("E_PATTERN" [=[function bad(item: Option[Int]):
    if case _ = item:
        pass
    else:
        pass]=])
reject("E_MUST_USE" [=[function bad(item: Result[Int, Text]):
    if case Ok(n) = item:
        ignore n]=])
reject("E_NAME" [=[function bad(item: Option[Int]):
    if case Some(n) = item:
        pass
    else:
        ignore n]=])
reject("E_MATCH" [=[function bad(item: Option[Int]) -> Int:
    return if case Some(n) = item:
        n]=])
reject("E_SYNTAX" [=[function bad(item: Option[Int]):
    if case Some(n) == item:
        pass]=])
# A shared result type can require evidence from several arms. Local
# bindings, guard effects and cleanup must stay in their own arm.
file(WRITE "${probe}" [=[function step(inout n: Int, x: Int) -> Int:
    n = n * 10 + x
    return x
function identity[T](x: T) -> T:
    return x
function choose(flag: Bool):
    var n = 0
    val x = "outside"
    val result = if flag:
        val x = 1
        val apply = identity
        ([step(inout n, apply(x))], [], [step(inout n, 2)])
    else:
        val x = 4
        ([], [step(inout n, 3)], [step(inout n, x)])
    assert x == "outside"
    if flag:
        assert result == ([1], [], [2])
        assert n == 12
    else:
        assert result == ([], [3], [4])
        assert n == 34
function select(value: Option[Int]):
    val r = match value:
        case Some(x) if x > 0:
            record(a = [x], b = [])
        case Some(x):
            record(b = [x == 0], a = [])
        case None:
            record(a = [], b = [])
    return_check(r.a, r.b, value)
function return_check(a: List[Int], b: List[Bool], v: Option[Int]):
    if v == Some(3):
        assert a == [3] and b.is_empty()
    elif v == Some(0):
        assert a.is_empty() and b == [true]
    else:
        assert a.is_empty() and b.is_empty()
choose(true)
choose(false)
select(Some(3))
select(Some(0))
select(None)
const PAIR = if true:
    ([], [1])
else:
    ([true], [])
assert PAIR == ([], [1])
function repeat(flag: Bool):
    val branch = if flag:
        val x = 5
        ([], [x])
    else:
        val x = false
        ([x], [])
    if flag:
        assert branch == ([], [5])
    else:
        assert branch == ([false], [])
    val rows = if flag:
        Array(([], [2]), ([], [4]))
    else:
        Array(([true], []), ([false], []))
    if flag:
        assert rows[0] == ([], [2])
    else:
        assert rows[1] == ([false], [])
    val left = if flag:
        val x = 7
        ([], (n) => x + n)
    else:
        val x = 8
        val f: (Int) -> Int effects [] = n => x + n
        ([false], f)
    val (items, apply_to) = left
    if flag:
        assert items.is_empty() and apply_to(2) == 9
    else:
        assert items == [false] and apply_to(2) == 10
repeat(false)
repeat(true)
function guarded(flag: Bool):
    var n = 0
    val items = match flag:
        case value if step(inout n, 1) == 1 and value:
            defer:
                ignore step(inout n, 4)
            val a = step(inout n, 2)
            ([a, step(inout n, 3)], [])
        case _:
            defer:
                ignore step(inout n, 7)
            val a = step(inout n, 5)
            ([], [a, step(inout n, 6)])
    if flag:
        assert n == 1234
        assert items == ([2, 3], [])
    else:
        assert n == 1567
        assert items == ([], [5, 6])
guarded(true)
guarded(false)

function nested_context(flag: Bool):
    val items = if flag:
        ([1], [2])
    else:
        match flag:
            case true:
                ([], [])
            case false:
                ([], [])
    ignore items
nested_context(false)

function nested_values(flag: Bool):
    var n = 0
    val x = "outside"
    val result = if flag:
        val x = step(inout n, 1)
        val apply = identity
        defer:
            ignore step(inout n, 6)
        match flag:
            case active if step(inout n, 2) == 2:
                defer:
                    ignore step(inout n, 5)
                do:
                    val y = apply(x)
                    val x = step(inout n, 3)
                    ([y, x, step(inout n, 4)], [], [active])
            case _:
                ([], [], [false])
    else:
        ([], [x], [])
    assert x == "outside"
    if flag:
        assert n == 123456
        assert result == ([1, 3, 4], [], [true])
    else:
        assert n == 0
        assert result == ([], ["outside"], [])
nested_values(true)
nested_values(false)

function mixed(flag: Bool):
    val populated: (List[Bool], List[UInt[8]]) = ([true], [1])
    val items = if flag:
        match flag:
            case true:
                ([], [])
            case false:
                ([], [2])
    else:
        populated
    if flag:
        assert items == ([], [])
    else:
        assert items == populated
    val inferred = if flag:
        identity(([], []))
    else:
        if flag:
            ([], [3])
        else:
            (["x"], [])
    if flag:
        assert inferred == ([], [])
    else:
        assert inferred == (["x"], [])
    var n = 0
    val from_call = if flag:
        if flag:
            ([], [])
        else:
            ([], [])
    else:
        identity(([false], [step(inout n, 7)]))
    if flag:
        assert n == 0 and from_call == ([], [])
    else:
        assert n == 7 and from_call == ([false], [7])
mixed(true)
mixed(false)

function byte_list(inout n: Int, x: UInt[8]) -> List[UInt[8]]:
    ignore step(inout n, 2)
    return [x]
function numeric(flag: Bool):
    var n = 0
    val xs: List[UInt[8]] = [0]
    val picked = if flag:
        match flag:
            case true:
                [255]
            case false:
                [1]
    else:
        byte_list(inout n, 0)
    val typed: List[UInt[8]] = picked
    if flag:
        assert n == 0 and typed == [255]
    else:
        assert n == 2 and typed == xs
    val arrays = Array([255], byte_list(inout n, 1), xs)
    if flag:
        assert n == 2
    else:
        assert n == 22
    assert arrays[0] == [255] and arrays[1] == [1]
numeric(true)
numeric(false)

function first_number[T](xs: List[T]) -> T:
    return xs[0]
function defaults(flag: Bool):
    val i = if flag:
        1
    else:
        first_number([])
    val f = if not flag:
        first_number([])
    else:
        1.25
    assert i == 1 and f == 1.25
defaults(true)
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/branches")
run(0 "" "^$" "${dir}/branches")
reject("E_LITERAL" [=[function too_large(flag: Bool, xs: List[UInt[8]]):
    val items = if flag:
        [256]
    else:
        xs
    ignore items]=])
reject("E_LITERAL" [=[function negative(x: UInt[8]):
    ignore Array(-1, x)]=])
reject("E_TYPE" [=[function incompatible(flag: Bool, a: Int, b: UInt[8]):
    val items = if flag:
        [a]
    else:
        [b]
    ignore items]=])
reject("E_LITERAL" [=[function conflict(flag: Bool):
    val populated: (List[Bool], List[UInt[8]]) = ([true], [1])
    val items = if flag:
        match flag:
            case true:
                ([], [])
            case false:
                ([], [256])
    else:
        populated
    ignore items]=])
reject("E_INFER" [=[function invalid(flag: Bool):
    val items = if flag:
        ([], [1])
    else:
        if flag:
            ([], [])
        else:
            ([], [2])
    ignore items]=])
reject("E_TYPE" [=[function invalid(flag: Bool):
    val items = if flag:
        ([true], [1])
    else:
        if flag:
            ([1], [])
        else:
            ([], [2])
    ignore items]=])
reject("E_NAME" [=[function invalid(flag: Bool):
    val items = if flag:
        if flag:
            val x = 1
            ([], [x])
        else:
            ([], [x])
    else:
        ([true], [])
    ignore items]=])
reject("E_MATCH" [=[function invalid(flag: Bool):
    val items = if flag:
        ([], [1])
    else:
        match flag:
            case true:
                ([true], [])
    ignore items]=])
reject("E_NAME" [=[function invalid(flag: Bool):
    val items = if flag:
        val one = 1
        ([one], [])
    else:
        ([], [one])
    ignore items]=])
reject("E_TYPE" [=[function invalid(flag: Bool):
    val items = match flag:
        case true:
            ([1], [])
        case false:
            (["x"], [true])
    ignore items]=])
reject("E_INFER" [=[function invalid(flag: Bool):
    val items = if flag:
        ([1], [])
    else:
        ([2], [])
    ignore items]=])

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
set(scores "${CMAKE_CURRENT_LIST_DIR}/../../examples/working/scores.lsyn")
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
