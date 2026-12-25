string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/list-pipeline-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status output errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
set(probe "${dir}/probe.lsyn")
file(WRITE "${probe}" [=[from std import list

function positive(n: Int) -> Bool:
    effects []
    assert n != 99
    return n > 0

function checked(n: Int) -> Result[Int, Int]:
    effects []
    assert n != 99
    if n < 0:
        return Err(n)
    return Ok(n + 1)

function add_checked(total: Int, n: Int) -> Result[Int, Int]:
    effects []
    val next = checked(n)?
    return Ok(total + next)

function initial() -> List[Int]:
    return [1]

function snapshots():
    var xs = initial()
    val before = xs
    var middle: List[Int] = []
    for i in range(0, 10000):
        if i == 5000:
            middle = xs
        xs.append(i)
    assert before == [1]
    assert middle.length() == 5001
    assert middle[5000] == 4999
    assert xs.length() == 10001
    assert xs[10000] == 9999

function retained():
    var xs: List[(Text, List[Int])] = [("a", [1])]
    val saved = xs
    for i in range(0, 64):
        xs.append(xs[0])
    assert saved.length() == 1
    assert saved[0][1] == [1]
    assert xs[64] == saved[0]

function change(flag: Bool):
    var xs = [1, 2]
    val original = xs
    if flag:
        xs.append(3)
    xs.append(4)
    assert original == [1, 2]
    if flag:
        assert xs == [1, 2, 3, 4]
    else:
        assert xs == [1, 2, 4]

function aliases():
    change(true)
    change(false)
    var a = [1, 2]
    val nested = [a]
    a.append(3)
    assert nested[0] == [1, 2]
    val read: () -> UInt[64] effects [] = () => a.length()
    a.append(4)
    assert read() == 3
    var names: List[Text] = ["A"]
    for i in range(0, 100):
        names.append(names[0])
    assert names[100] == "A"

function scale():
    var xs = [1]
    for i in range(0, 13):
        xs += xs
    val doubled = list.map(xs, x => x * 2)
    assert doubled.length() == 8192
    assert doubled[8191] == 2
    val keep = list.filter(doubled, x => x == 2)
    assert keep.length() == 8192
    match list.try_map(keep, checked):
        case Ok(values):
            assert values[8191] == 3
        case Err(_):
            assert false

@entry
function main():
    val xs = [1, 2, 3]
    val offset = 2
    assert list.map(xs, n => n + offset) == [3, 4, 5]
    assert list.map(xs, x => list.map(xs, y => x * y))[1][2] == 6
    assert list.fold(xs, "", (acc, n) => f"{acc}{n}") == "123"
    assert list.any([0, 1, 99], positive)
    assert not list.all([1, 0, 99], positive)
    assert list.find([0, 2, 99], positive) == Some(2)
    val empty: List[Int] = []
    assert list.map(empty, x => x + 1).is_empty()
    assert list.filter(empty, positive).is_empty()
    assert list.fold(empty, 42, (acc, n) => acc + n) == 42
    assert list.all(empty, positive)
    assert not list.any(empty, positive)
    assert list.find(empty, positive) == None
    val odd = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17]
    assert list.filter(odd, x => x % 4 == 1) == [1, 5, 9, 13, 17]
    assert list.map(odd, x => 18 - x)[16] == 1
    match list.try_map(odd + [-5, -6, 99] + odd, checked):
        case Err(n):
            assert n == -5
        case Ok(_):
            assert false
    match list.try_map([-2] + odd + [99], checked):
        case Err(n):
            assert n == -2
        case Ok(_):
            assert false
    match list.try_fold([1, 3, -7, 99], 10, add_checked):
        case Err(n):
            assert n == -7
        case Ok(_):
            assert false
    match list.try_fold(xs, 10, add_checked):
        case Ok(total):
            assert total == 19
        case Err(_):
            assert false
    aliases()
    snapshots()
    retained()
    scale()
]=])

function(example)
    run(0 "Sum of positive squares: 25\n" "^$" ${ARGN} " 3 " -2 0 4)
    run(0 "Sum of positive squares: 0\n" "^$" ${ARGN})
    run(2 "Expected integer arguments\n" "^$" ${ARGN} 1 bad 3)
endfunction()
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
    example("${CLI}" "${mode}" "${SOURCE}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/test")
run(0 "" "^$" "${dir}/test")
run(0 "" "^$" "${CLI}" build "${SOURCE}" "${dir}/app")
example("${dir}/app")

# Give the two 10000-iteration update loops their own step budget.
file(WRITE "${probe}" [=[function updates():
    var xs = [1]
    for i in range(0, 10000):
        xs += [i]
    val saved = xs
    for i in range(0, 10000):
        xs[i] += 1
    assert xs[1] == 1
    assert saved[1] == 0
    assert saved[9999] == 9998
    assert xs[9999] == 9999
    xs += []
    xs += xs
    assert xs[10002] == 1
    assert xs.length() == 20002

function nested_writes():
    var rows = [["one", "two"], ["second"]]
    val before = rows
    rows[0][1] = "changed"
    rows[0] += rows[1]
    rows[1] = rows[0]
    rows[0][0] = "later"
    assert before[0][1] == "two"
    assert rows[0] == ["later", "changed", "second"]
    assert rows[1] == ["one", "changed", "second"]
    val snapshot = rows
    rows += snapshot
    rows[3] = []
    assert snapshot.length() == 2
    assert rows[3].is_empty()
    assert rows[0] == rows[2]

@entry
function main():
    updates()
    nested_writes()
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/updates")
run(0 "" "^$" "${dir}/updates")

get_filename_component(examples "${SOURCE}" DIRECTORY)
function(running_total)
    run(0 "12 -> 12\n-4 -> 8\n5 -> 13\n" "^$" ${ARGN} 12 -4 5)
    run(0 "9 -> 9\n" "^$" ${ARGN} 9)
    run(2 "Expected integer changes\n" "^$" ${ARGN} 1 bad 4)
    run(2 "Usage: running_total CHANGE...\n" "^$" ${ARGN})
endfunction()
foreach(mode start start-jit)
    running_total("${CLI}" "${mode}" "${examples}/running_total.lsyn")
endforeach()
run(0 "" "^$" "${CLI}" build "${examples}/running_total.lsyn" "${dir}/totals")
running_total("${dir}/totals")

function(playlist)
    run(0 "Prelude\nFinale\n" "^$" ${ARGN} Prelude --save Draft --restore Encore --restore Finale)
    run(0 "A\nB\n" "^$" ${ARGN} A --save B --save C --restore)
    run(0 "" "^$" ${ARGN} --save A --restore)
    run(2 "No saved playlist\n" "^$" ${ARGN} A --restore)
endfunction()
foreach(mode start start-jit)
    playlist("${CLI}" "${mode}" "${examples}/playlist.lsyn")
endforeach()
run(0 "" "^$" "${CLI}" build "${examples}/playlist.lsyn" "${dir}/playlist")
playlist("${dir}/playlist")

# A single pass at the former default element limit. Keep the step budgets
# independent of the smaller mixed workload above.
file(WRITE "${probe}" [=[from std import list

function checked(n: Int) -> Result[Int, Bool]:
    return Ok(n + 1)

@entry
function main(args: List[Text]):
    var xs = [1]
    for i in range(0, 16):
        xs += xs
    match args:
        case ["map"]:
            val ys = list.map(xs, x => x + 1)
            assert ys.length() == 65536
            assert ys[65535] == 2
        case ["filter"]:
            val ys = list.filter(xs, x => x > 0)
            assert ys.length() == 65536
            assert ys[65535] == 1
        case ["try_map"]:
            match list.try_map(xs, checked):
                case Ok(ys):
                    assert ys.length() == 65536
                    assert ys[65535] == 2
                case Err(_):
                    assert false
        case _:
            assert false
]=])
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/large")
foreach(op map filter try_map)
    foreach(mode start start-jit)
        run(0 "" "^$" "${CLI}" "${mode}" "${probe}" "${op}")
    endforeach()
    run(0 "" "^$" "${dir}/large" "${op}")
endforeach()

file(WRITE "${probe}" [=[from std import list
function log(n: Int) -> Int:
    ignore console.write_line(f"{n}")
    return n

@entry
function main():
    ignore list.map([1], log)
]=])
run(1 "" "E_EFFECT.*io" "${CLI}" check "${probe}")
file(WRITE "${probe}" [=[from std import list, numbers
@entry
function main():
    val lost = list.try_map(["invalid"], numbers.parse_int)
]=])
run(1 "" "E_MUST_USE" "${CLI}" check "${probe}")
file(REMOVE_RECURSE "${dir}")
