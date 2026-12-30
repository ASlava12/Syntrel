string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/sequence-patterns-${id}")
file(MAKE_DIRECTORY "${dir}")
set(probe "${dir}/patterns.lsyn")
function(run status errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${expected_out}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
file(WRITE "${probe}" [=[function edges(items: List[Int]) -> Int:
    return match items:
        case []:
            0
        case [only,]:
            only
        case [a, *_, b] if a < b:
            b - a
        case [first, *_, last]:
            first + last

function shape(items: List[List[Text]]) -> Text:
    return match items:
        case [["a", x]] | [[x, "b"]]:
            x
        case [[], *_, [*_, last]]:
            last
        case _:
            "other"

function flags(items: List[Bool]) -> Bool:
    return match items:
        case []:
            false
        case [true, *_]:
            true
        case [false, *_]:
            false

function array(items: Array[Int, 3]) -> Int:
    return match items:
        case [0, _, x]:
            x
        case [x, *_, _]:
            x

function ends_with(xs: List[Text], expected: Text) -> Bool:
    return match xs:
        case [*_, =expected]:
            true
        case _:
            false

function once(inout count: Int) -> List[Int]:
    count += 1
    return [1, 2]

function reparse(xs: List[Int]) -> List[Int]:
    match xs:
        case [9, *inside, 8]:
            return match inside:
                case []:
                    []
                case [0, *tail, 1] | [2, *tail, 3] if not tail.is_empty():
                    tail.to_list()
                case alias:
                    alias.to_list()
        case _:
            return []

function copy_array(xs: Array[Text, 4]) -> List[Text]:
    return match xs:
        case ["start", *mid, "stop"]:
            mid.to_list()
        case _:
            xs[::-1]

function checked(xs: Array[Int, 3], step: Int) -> Int:
    return match xs.try_slice(0, 3, step):
        case Ok([a, b]):
            a + b
        case Err(SequenceError.ZeroStep):
            -1
        case Ok(_) | Err(_):
            0

function multiple(xs: Array[Int, 3]) -> Int:
    match xs:
        case [0, *rest] | [_, _, *rest]:
            return match rest:
                case [a, b]:
                    a + b
                case [x]:
                    x

function deep(xs: Array[Int, 5]) -> Int:
    match xs:
        case [_, *rest, _]:
            match rest:
                case [_, *rest, _]:
                    return match rest:
                        case [item]:
                            item

function rebinding(initial: List[Int], other: List[Int]) -> Int:
    var xs = initial
    var acc = 0
    var n = 0
    while n < 4:
        match xs:
            case [_, *rest]:
                for item in rest:
                    acc += item
                    xs = other
                acc += rest[0]
            case _:
                return -1
        n += 1
    return acc

function snapshot(change: Bool) -> Int:
    var xs = [9, 3, 5, 1]
    var total = 0
    match xs:
        case [_, *rest, _]:
            if change:
                xs = [0]
            for item in rest:
                if item == 3:
                    continue
                total += item
            total += rest[0]
        case _:
            pass
    return total + xs[0]

function alternative(rows: List[List[Int]]) -> Int:
    return match rows:
        case [[0, *tail], _] | [_, [1, *tail]] if not tail.is_empty():
            tail[0]
        case _:
            0

function middle(xs: List[Int]) -> Int:
    var sum = 0
    match xs:
        case [first, *rest, last] if not rest.is_empty():
            for item in rest:
                sum += item
            assert rest.get(rest.length()) == None
            assert rest.get(-1) == None
            assert rest.get(184467440737095516160000) == None
            assert rest.get(0) == Some(rest[0])
            return sum
        case [_, *empty, _]:
            assert empty.is_empty()
            assert empty.get(0) == None
            return 0
        case _:
            return -1

function select(xs: List[Int]) -> List[Int]:
    return match xs:
        case [0, *rest] | [*rest, 0]:
            rest.to_list()
        case _:
            []

function fixed(xs: Array[Int, 4]) -> Int:
    return match xs:
        case [_, *mid, _]:
            mid[0] + mid[1]

function nested(xs: List[List[Text]]) -> Text:
    return match xs:
        case [[_, *tail]] if tail.length() == 1:
            tail[0]
        case _:
            "empty"

@entry
function main():
    assert reparse([9, 8]).is_empty()
    assert reparse([9, 0, 1, 8]) == [0, 1]
    assert reparse([9, 2, 4, 5, 3, 8]) == [4, 5]
    assert reparse([9, 0, 7, 1, 8]) == [7]
    assert copy_array(Array("start", "a", "b", "stop")) == ["a", "b"]
    assert copy_array(Array("a", "b", "c", "d")) == ["d", "c", "b", "a"]
    assert checked(Array(3, 5, 7), 2) == 10
    assert checked(Array(3, 5, 7), 0) == -1
    val empty: Array[Int, 0] = Array()
    assert empty[:].is_empty()
    val nested_lists: Array[List[Int], 3] = Array([1], [2], [3])
    assert nested_lists[1:] == [[2], [3]]
    assert multiple(Array(0, 2, 4)) == 6
    assert multiple(Array(1, 2, 4)) == 4
    assert deep(Array(1, 2, 3, 4, 5)) == 3
    assert rebinding([0, 1, 2], [0, 3, 4]) == 34
    assert snapshot(true) == 8
    assert snapshot(false) == 17
    assert alternative([[0, 7], [1, 8]]) == 7
    assert alternative([[2, 7], [1, 8]]) == 8
    assert alternative([[0], [1]]) == 0
    assert middle([2, 4, 6, 8]) == 10
    assert middle([1, 3]) == 0
    assert middle([]) == -1
    assert fixed(Array(2, 3, 5, 6)) == 8
    assert select([0, 3, 4]) == [3, 4]
    assert select([3, 4, 0]) == [3, 4]
    assert select([0]).is_empty()
    assert nested([["hi", "ok"]]) == "ok"
    assert ends_with(["x", "y"], "y")
    assert not ends_with(["x"], "y")
    assert not ends_with([], "y")
    assert edges([]) == 0
    assert edges([3]) == 3
    assert edges([2, 8]) == 6
    assert edges([9, 0, 0, 4]) == 13
    assert shape([["a", "first"]]) == "first"
    assert shape([["second", "b"]]) == "second"
    assert shape([[], ["middle"], ["a", "last"]]) == "last"
    assert shape([[], []]) == "other"
    assert shape([[]]) == "other"
    assert not flags([])
    assert flags([true, false])
    assert not flags([false])
    assert array(Array(0, 1, 2)) == 2
    assert array(Array(3, 0, 1)) == 3
    var count = 0
    val value = match once(inout count):
        case [2, b]:
            b
        case [1, b]:
            b + 1
        case _:
            0
    assert count == 1
    assert value == 3
]=])
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "^$" "${CLI}" build "${probe}" "${dir}/patterns")
run(0 "^$" "${dir}/patterns")
function(reject type pattern diagnostic)
    file(WRITE "${probe}" "function bad(xs: ${type}) -> Int:\n    return match xs:\n        case ${pattern}:\n            1\n")
    run(1 "${diagnostic}" "${CLI}" check "${probe}")
endfunction()
reject("List[Int]" "[x, x]" "E_NAME")
reject("List[Int]" "[*_, *_]" "E_PATTERN")
reject("List[Int]" "[first, *first]" "E_NAME")
reject("List[Int]" "[*rest] | [rest]" "E_PATTERN")
reject("List[List[Int]]" "[rest] | [*rest]" "E_PATTERN")
reject("List[Int]" "[true]" "E_TYPE")
reject("Text" "[a]" "E_TYPE")
reject("Array[Int, 2]" "[a]" "E_PATTERN")
reject("List[Int]" "[] | [_]" "E_MATCH")
reject("List[Int]" "[*_, 1] | [0, 1]" "E_PATTERN")
reject("List[Int]" "[a] | [b, *_]" "E_PATTERN")
reject("List[Bool]" "[] | [true, *_] | [*_, false]" "E_MATCH")
function(no_escape expression)
    file(WRITE "${probe}" "function bad(xs: List[Int]) -> List[Int]:\n    return match xs:\n        case [*rest]:\n            ${expression}\n")
    run(1 "E_ACCESS" "${CLI}" check "${probe}")
endfunction()
no_escape("rest")
no_escape("return match rest:\n                case alias:\n                    alias")
function(reject_array_view pattern diagnostic)
    file(WRITE "${probe}" "function bad(xs: Array[Int, 3]) -> Int:\n    match xs:\n        case [0, *tail] | [_, _, *tail]:\n            return match tail:\n                case ${pattern}:\n                    1\n")
    run(1 "${diagnostic}" "${CLI}" check "${probe}")
endfunction()
reject_array_view("[_]" "E_MATCH")
reject_array_view("[_, _, _]" "E_PATTERN")
no_escape("val pair = with val group = tasks.scope():\n                val a = group.spawn(() => rest[0])\n                val b = group.spawn(() => rest[1])\n                (group.join(a), group.join(b))\n            xs")
no_escape("val cb: () -> Int effects [] = () => rest[0]\n            xs")
no_escape("rest.append(2)\n            xs")
no_escape("rest[0] = 4\n            xs")
file(WRITE "${probe}" [=[function invalid(xs: List[Int]) -> Int:
    return match xs:
        case [_, *middle, _]:
            middle[0]
        case _:
            0

@entry
function main():
    assert invalid([4, 5]) == 5
]=])
foreach(mode start start-jit)
    run(1 "E_INDEX" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "^$" "${CLI}" build "${probe}" "${dir}/bounds")
run(1 "E_INDEX" "${dir}/bounds")
set(join_args "${CMAKE_CURRENT_LIST_DIR}/../../examples/working/join_args.lsyn")
function(join_cli)
    set(expected_out "один → два → три\n")
    run(0 "^$" ${ARGN} " → " один два три)
    set(expected_out "solo\n")
    run(0 "^$" ${ARGN} "," solo)
    set(expected_out "Usage: join_args SEPARATOR ITEM...\n")
    run(2 "^$" ${ARGN} ",")
endfunction()
foreach(mode start start-jit)
    join_cli("${CLI}" "${mode}" "${join_args}")
endforeach()
run(0 "^$" "${CLI}" build "${join_args}" "${dir}/join")
join_cli("${dir}/join")
set(week "${CMAKE_CURRENT_LIST_DIR}/../../examples/working/week.lsyn")
function(week_cli)
    set(expected_out "Sat\nSun\n")
    run(0 "^$" ${ARGN} weekend)
    set(expected_out "Sun\nSat\n")
    run(0 "^$" ${ARGN} weekend --reverse)
    set(expected_out "Fri\nThu\nWed\nTue\nMon\n")
    run(0 "^$" ${ARGN} workdays --reverse)
    set(expected_out "Mon\nTue\nWed\nThu\nFri\n")
    run(0 "^$" ${ARGN} workdays)
    set(expected_out "Mon\nTue\nWed\nThu\nFri\nSat\nSun\n")
    run(0 "^$" ${ARGN} all)
    set(expected_out "Sun\nSat\nFri\nThu\nWed\nTue\nMon\n")
    run(0 "^$" ${ARGN} all --reverse)
    set(expected_out "Usage: week (all | workdays | weekend) [--reverse]\n")
    run(2 "^$" ${ARGN} all --bad)
    run(2 "^$" ${ARGN} weekend --reverse --reverse)
    run(2 "^$" ${ARGN})
endfunction()
foreach(mode start start-jit)
    week_cli("${CLI}" "${mode}" "${week}")
endforeach()
run(0 "^$" "${CLI}" build "${week}" "${dir}/week")
week_cli("${dir}/week")
file(REMOVE_RECURSE "${dir}")
