string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/collections-${id}")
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
file(WRITE "${probe}" [=[from std.collections import Map, Set, try_from_entries, MapError

@entry
function main():
    var m: Map[Text, Int] = Map()
    assert m.is_empty()
    assert m.put("b", 1) == None
    assert m.put("a", 2) == None
    assert m.put("b", 3) == Some(1)
    assert m.put("d", 5) == None
    assert m.put("c", 6) == None
    assert m.length() == 4
    assert m.keys() == ["a", "b", "c", "d"]
    assert m.values() == [2, 3, 6, 5]
    assert m.contains("a")
    assert m.get("z") == None
    assert m.entries() == [("a", 2), ("b", 3), ("c", 6), ("d", 5)]
    assert m.remove("b") == Some(3)
    assert m.remove("b") == None
    val unique = Set::[Int].from_values([3, 1, 3])
    assert unique.values() == [1, 3]
    var items: Set[Int] = Set()
    assert items.is_empty()
    assert items.add(2)
    assert not items.add(2)
    assert items.add(-1)
    assert items.contains(-1)
    assert items.length() == 2
    assert items.values() == [-1, 2]
    assert items.remove(2)
    assert not items.remove(2)
    match try_from_entries([("a", 1), ("a", 2)]):
        case Err(MapError.DuplicateKey):
            pass
        case _:
            assert false
    val saved = m
    var snapshot = m.entries()
    snapshot[0] = ("changed", 0)
    assert m.get("a") == Some(2)
    assert m.remove("a") == Some(2)
    assert saved.get("a") == Some(2)
    var seen: List[Int] = []
    for value in items:
        seen.append(value)
    assert seen == [-1]
    var changing = saved
    var keys: List[Text] = []
    for (key, _) in changing:
        keys.append(key)
        ignore changing.remove(key)
    assert keys == saved.keys()
    assert changing.is_empty()
    var nested: Map[Int, Option[Int]] = Map()
    assert nested.put(1, None) == None
    assert nested.get(1) == Some(None)
    assert nested.get(2) == None
    match try_from_entries([("d", 5), ("c", 6)]):
        case Ok(other):
            assert other.entries() == m.entries()
        case _:
            assert false
]=])
function(demo)
    run(0 "a: 2\nb: 1\nя: 1\n" "^$" ${ARGN} b a я a)
    run(0 "" "^$" ${ARGN})
endfunction()
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
    demo("${CLI}" "${mode}" "${SOURCE}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/test")
run(0 "" "^$" "${dir}/test")
run(0 "" "^$" "${CLI}" build "${SOURCE}" "${dir}/app")
demo("${dir}/app")
foreach(statement "ignore m.pairs" "m.pairs = []" "m.pairs[0][1] = 4" "m.pairs.append((1, 2))"
        "m = Map([(1, 2)])" "m = Map(pairs = [(1, 2)])" "ignore Map.try_create([(1, 2)])"
        "match m:\n        case Map(pairs):\n            pass"
        "match m:\n        case Map(pairs = xs):\n            pass")
    file(WRITE "${probe}" "from std.collections import Map\nfunction bad(inout m: Map[Int, Int]):\n    ${statement}\n")
    run(1 "" "E_VISIBILITY.*pairs" "${CLI}" check "${probe}")
endforeach()
file(WRITE "${dir}/model.lsyn" [=[module model
public struct Box:
    module secret: Int = 1
    public value: Int

public struct Callback:
    module call: (Int) -> Int effects []
]=])
file(WRITE "${probe}" [=[from model import Box
@entry
function main():
    assert Box(value = 7).value == 7
]=])
run(0 "" "^$" "${CLI}" start "${probe}")
foreach(expr "Box(value = 7, secret = 8).value" "cb.call(1)")
    file(WRITE "${probe}" "from model import Box, Callback\nfunction read(cb: Callback) -> Int:\n    return ${expr}\n")
    run(1 "" "E_VISIBILITY" "${CLI}" check "${probe}")
endforeach()
file(WRITE "${probe}" [=[
from std.collections import Map

@entry
function main():
    val nums = {
        "a": 1,
        "b": 2,
        "c": 3,
    }
    assert nums.get("b") == Some(2)
    var responses: Map[Int, Result[Int, Bool]] = {2: Ok(1), 1: Err(false)}
    match responses.put(2, Ok(2)):
        case Some(Ok(1)):
            pass
        case _:
            assert false
    match responses.remove(1):
        case Some(Err(false)):
            pass
        case _:
            assert false
    ignore responses
    val empty: Map[Text, Int] = {}
    assert empty.is_empty()
    val fixed: Map[UInt[8], Int[16]] = {1: 2, 3: 4}
    assert fixed.length() == 2
    val deep = {"x": {"a": 1, "b": 2}, "y": {"c": 4, "d": 3}}
    assert deep.length() == 2
    val table: Map[Int, Map[Text, Int]] = {1: {}, 2: {"a": 1}}
    assert table.length() == 2
    assert {1: 2, 2: 3}.get(1) == Some(2)
    assert f"{({1: 2, 2: 3}).length()}" == "2"
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/literal")
run(0 "" "^$" "${dir}/literal")
file(WRITE "${probe}" [=[
function trace(x: Int) -> Int:
    ignore console.write_line(f"{x}")
    return x

@entry
function main():
    val nums = {trace(1): trace(11), trace(2): trace(22), trace(1): trace(33), trace(4): trace(44)}
    ignore nums
]=])
set(duplicate "E_ASSERT.*duplicate key in Map literal.*probe[.]lsyn:7:")
foreach(mode start start-jit)
    run(1 "1\n11\n2\n22\n1\n" "${duplicate}" "${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/duplicate")
run(1 "1\n11\n2\n22\n1\n" "${duplicate}" "${dir}/duplicate")
file(WRITE "${probe}" [=[val nums = {"a": 1, "\x61": 2}
]=])
run(1 "" "E_DUPLICATE_KEY.*first occurrence" "${CLI}" check "${probe}")
file(WRITE "${probe}" "val nums = {0x10: 1, 16: 2}\n")
run(1 "" "E_DUPLICATE_KEY.*first occurrence" "${CLI}" check "${probe}")
file(WRITE "${probe}" "val nums = {}\n")
run(1 "" "E_INFER" "${CLI}" check "${probe}")
file(WRITE "${probe}" "val nums = {1: 2, 3: true}\n")
run(1 "" "E_TYPE" "${CLI}" check "${probe}")
file(WRITE "${probe}" "val nums = {-1: 1, 1 - 2: 2}\n")
run(1 "" "E_DUPLICATE_KEY.*first occurrence" "${CLI}" check "${probe}")
file(WRITE "${probe}" "val nums = {0: 0")
foreach(i RANGE 1 300)
    file(APPEND "${probe}" ", ${i}: ${i}")
endforeach()
file(APPEND "${probe}" "}\nassert nums.length() == 301\n")
run(0 "" "^$" "${CLI}" start "${probe}")
file(WRITE "${probe}" [=[from std.collections import Map
val lost: Map[Int, Result[Int, Bool]] = {2: Ok(1), 1: Err(false)}
]=])
run(1 "" "E_MUST_USE.*lost" "${CLI}" check "${probe}")
get_filename_component(examples "${SOURCE}" DIRECTORY)
foreach(mode start start-jit)
    run(0 "404: Not Found\n200: OK\n500: Unknown\n" "^$" "${CLI}" "${mode}" "${examples}/status_codes.lsyn" 404 200 500)
endforeach()
file(REMOVE_RECURSE "${dir}")
