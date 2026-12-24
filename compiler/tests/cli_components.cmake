string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/new-lang-components-${id}")
file(MAKE_DIRECTORY "${dir}/math")
function(fail message)
    file(REMOVE_RECURSE "${dir}")
    message(FATAL_ERROR "${message}")
endfunction()
function(run expect expected_out expected_err)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
    if(NOT status STREQUAL "${expect}" OR NOT out STREQUAL "${expected_out}" OR NOT err MATCHES "${expected_err}")
        fail("${ARGN} returned ${status}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
set(root "${dir}/functions.lang")
set(expected "${dir}/contract.lang")
set(math "${dir}/math/numbers.lang")
set(image "${dir}/function.nlang")
file(WRITE "${math}" [=[module math.numbers

public function scale(value: Int[32]) -> Int[32]:
    return value * 3

public function other(value: Text) -> List[Text]:
    return [value]
]=])
file(WRITE "${root}" [=[module app
from math.numbers import scale, other

public function calculate(value: Int[32]) -> Int[32]:
    assert value >= 0, "negative input"
    return scale(value) + 2

public function unreachable(value: Text) -> List[Text]:
    return other(value)
]=])
file(WRITE "${expected}" [=[module app

public function calculate(value: Int[32]) -> Int[32]:
    return value
]=])
run(0 "" "^$" "${CLI}" build-component "${root}" calculate "${image}")
set(checked "OK: checked 1 component v1 contract\n")
run(0 "${checked}" "^$" "${CLI}" check-component "${expected}" calculate "${image}")
run(1 "" "E_IO" "${CLI}" check-component "${expected}" calculate "${dir}/missing")
run(1 "" "E_COMPONENT_ABI" "${CLI}" check-component "${expected}" calculate "${root}")
run(0 "" "^$" "${CLI}" build-component --trace "${root}" calculate "${dir}/trace.nlang")
run(0 "${checked}" "^$" "${CLI}" check-component "${expected}" calculate "${dir}/trace.nlang")
# A loader would exit with 73 before reading the invalid descriptor.
file(WRITE "${dir}/probe.cpp" [=[
#include <cstdlib>
__attribute__((constructor)) static void on_load() { std::_Exit(73); }
extern "C" const unsigned char new_lang_component_v1[128] = {};
]=])
if(HOST_APPLE)
    set(shared -dynamiclib)
else()
    set(shared -shared)
endif()
run(0 "" "^$" "${CXX}" -std=c++20 -fPIC ${shared} "${dir}/probe.cpp" -o "${dir}/probe.nlang")
run(1 "" "E_COMPONENT_ABI.*descriptor" "${CLI}" check-component "${expected}" calculate "${dir}/probe.nlang")
run(0 "OK: checked 1 component v1 contract\n" "^$" "${CLI}" check-api "${expected}" "${root}" --component calculate)
run(0 "14\n" "^$" "${CLI}" run-component "${expected}" calculate "${image}" 4)
run(1 "" "E_ASSERT.*negative input.*functions[.]lang:5:" "${CLI}" run-component "${expected}" calculate "${image}" -1)
run(1 "" "E_COMPONENT_LOAD" "${CLI}" run-component "${expected}" calculate "${dir}/missing" 4)
run(1 "" "E_IO" "${CLI}" build-component "${root}" calculate "${math}")

if(HOST_APPLE)
    set(nm_args -gU)
else()
    set(nm_args -D --defined-only)
endif()
execute_process(COMMAND "${NM}" ${nm_args} "${image}" RESULT_VARIABLE status OUTPUT_VARIABLE exports ERROR_VARIABLE err)
string(REGEX MATCHALL "[^\n]+" exported_lines "${exports}")
list(LENGTH exported_lines export_count)
if(NOT status STREQUAL "0" OR NOT export_count EQUAL 2
   OR NOT exports MATCHES "new_lang_component_v1\n" OR NOT exports MATCHES "new_lang_entry\n")
    fail("expected only the v1 descriptor and scalar entry, got [${exports}] [${err}]")
endif()
file(WRITE "${expected}" [=[module app

public function calculate(value: UInt[32]) -> Int[32]:
    return 0
]=])
run(3 "BREAK app::calculate  parameter 1 changed from UInt[32] to Int[32]\n" "^$" "${CLI}" check-api "${expected}" "${root}" --component calculate)
run(1 "" "E_COMPONENT_ABI.*signature" "${CLI}" check-component "${expected}" calculate "${image}")
run(1 "" "E_COMPONENT_ABI.*signature" "${CLI}" run-component "${expected}" calculate "${image}" 4)
file(WRITE "${expected}" [=[module app

public function calculate(borrow value: Int[32]) -> Int[32]:
    return value
]=])
run(3 "BREAK app::calculate  parameter 1 passing mode changed\n" "^$" "${CLI}" check-api "${expected}" "${root}" --component calculate)
run(1 "" "E_COMPONENT_ABI.*signature" "${CLI}" check-component "${expected}" calculate "${image}")
run(1 "" "E_COMPONENT_ABI.*signature" "${CLI}" run-component "${expected}" calculate "${image}" 4)
file(WRITE "${expected}" [=[module app

public function calculate(value: Int[32]) -> Int[32]:
    return value
]=])
foreach(policy one-shot pinned cold=0 cold=100000 cold=9223372036854775807)
    if(policy STREQUAL "one-shot")
        set(lines "released\nno idle component released\nreleased")
    elseif(policy STREQUAL "cold=0")
        set(lines "retained\nreleased idle component\nreleased")
    else()
        set(lines "retained\nno idle component released\nretained")
    endif()
    file(WRITE "${dir}/commands" ":status\n:collect\n:status\n\n:quit\n")
    execute_process(COMMAND "${CLI}" component-session "${expected}" calculate "${image}" "${policy}" 4
        INPUT_FILE "${dir}/commands" RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
    if(NOT status STREQUAL "0" OR NOT out STREQUAL "14\n${lines}\n14\n" OR NOT err STREQUAL "")
        fail("unexpected session result for ${policy} (${status}), stdout [${out}], stderr [${err}]")
    endif()
endforeach()

run(1 "" "E_LOAD" "${CLI}" component-session "${expected}" calculate "${image}" declared 4)
function(declared_policy annotation expected_lines)
    file(WRITE "${expected}" "module app\n@load(LoadPolicy.${annotation})\npublic function calculate(value: Int[32]) -> Int[32]:\n    return value\n")
    execute_process(COMMAND "${CLI}" component-session "${expected}" calculate "${image}" declared 4
        INPUT_FILE "${dir}/commands" RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
    if(NOT status STREQUAL "0" OR NOT out STREQUAL "14\n${expected_lines}\n14\n" OR NOT err STREQUAL "")
        fail("unexpected declared retention for ${annotation} (${status}), stdout [${out}], stderr [${err}]")
    endif()
endfunction()
declared_policy("OneShot" "released\nno idle component released\nreleased")
declared_policy("Hot" "retained\nno idle component released\nretained")
declared_policy("Cold(idle = Duration.milliseconds(0))" "retained\nreleased idle component\nreleased")
declared_policy("Cold(idle = Duration.seconds(60))" "retained\nno idle component released\nretained")
# An explicit host override takes precedence over the declared cold policy.
execute_process(COMMAND "${CLI}" component-session "${expected}" calculate "${image}" one-shot 4
    INPUT_FILE "${dir}/commands" RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
if(NOT status STREQUAL "0" OR NOT out STREQUAL "14\nreleased\nno idle component released\nreleased\n14\n" OR NOT err STREQUAL "")
    fail("explicit host policy did not override @load")
endif()
file(WRITE "${dir}/stacked.lang" "@entry\n@load(LoadPolicy.Hot)\nfunction launch() -> ExitStatus:\n    return ExitStatus(0)\n")
run(0 "" "^$" "${CLI}" start "${dir}/stacked.lang")
run(0 "" "^$" "${CLI}" start-jit "${dir}/stacked.lang")
foreach(policy "Unknown" "Cold(idle = Duration.seconds(9223372036854776))" "Cold(idle = Duration.minutes(1))")
    file(WRITE "${dir}/invalid.lang" "@load(LoadPolicy.${policy})\nfunction bad():\n    pass\n")
    run(1 "" "E_LOAD" "${CLI}" check "${dir}/invalid.lang")
endforeach()
file(WRITE "${dir}/invalid.lang" "@load(LoadPolicy.Hot)\n@load(LoadPolicy.OneShot)\nfunction bad():\n    pass\n")
run(1 "" "E_LOAD.*duplicate" "${CLI}" check "${dir}/invalid.lang")
file(WRITE "${dir}/invalid.lang" "@load(LoadPolicy.Hot)\nstruct Bad:\n    pass\n")
run(1 "" "E_LOAD" "${CLI}" check "${dir}/invalid.lang")

set(typed "${dir}/typed.lang")
file(WRITE "${typed}" [=[struct Reading:
    first: Int[32]
    second: Int[32]

function reading(value: Int[32]) -> Reading:
    return Reading(first = value, second = 2)

function huge(value: Int) -> Int:
    return value + 1

function text(value: Text) -> Text:
    return value

function list_value(values: List[Int]) -> List[Int]:
    return values

function console_write(value: Text) -> Result[Unit, ConsoleError]:
    return console.write(value)
]=])
foreach(name reading huge text list_value console_write)
    run(0 "" "^$" "${CLI}" build-component "${typed}" "${name}" "${dir}/${name}.nlang")
    run(0 "${checked}" "^$" "${CLI}" check-component "${typed}" "${name}" "${dir}/${name}.nlang")
endforeach()
run(0 "340282366920938463463374607431768211456\n" "^$" "${CLI}" run-component "${typed}" huge
    "${dir}/huge.nlang" 340282366920938463463374607431768211455)
run(0 "\"aé😀\"\n" "^$" "${CLI}" run-component "${typed}" text "${dir}/text.nlang" "aé😀")
run(0 "[1, -3, 5]\n" "^$" "${CLI}" run-component "${typed}" list_value "${dir}/list_value.nlang" "[1,-3,5]")
execute_process(COMMAND "${CLI}" run-component "${typed}" console_write "${dir}/console_write.nlang" "text"
    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
if(NOT status STREQUAL "0" OR NOT out MATCHES "ConsoleError[.]Unavailable" OR NOT err STREQUAL "")
    fail("console returned ${status}, stdout [${out}], stderr [${err}]")
endif()
file(WRITE "${expected}" [=[struct Reading:
    second: Int[32]
    first: Int[32]

function reading(value: Int[32]) -> Reading:
    return Reading(first = value, second = 2)
]=])
run(3 "BREAK reading  result definition changed for Reading\n" "^$" "${CLI}" check-api "${expected}" "${typed}" --component reading)
run(1 "" "E_COMPONENT_ABI.*signature" "${CLI}" run-component "${expected}" reading "${dir}/reading.nlang" 4)
run(1 "" "E_COMPONENT_ABI.*signature" "${CLI}" check-component "${expected}" reading "${dir}/reading.nlang")
# An inferred error set is part of the v1 contract even if the successful
# invocation would return the same value in both versions.
set(old_sensor "${CMAKE_CURRENT_LIST_DIR}/../../examples/api/v1/sensor.lang")
set(new_sensor "${CMAKE_CURRENT_LIST_DIR}/../../examples/api/v2/sensor.lang")
set(sensor_image "${dir}/sensor.nlang")
run(3 "BREAK sensor::read_count  result changed from Result[Int, Text] to Result[Int, Int | Text]\n" "^$"
    "${CLI}" check-api "${old_sensor}" "${new_sensor}" --component read_count)
run(0 "" "^$" "${CLI}" build-component "${new_sensor}" read_count "${sensor_image}")
run(1 "" "E_COMPONENT_ABI.*signature" "${CLI}" check-component "${old_sensor}" read_count "${sensor_image}")
run(0 "Result[Int, Int | Text].Err(error = Int(101))\n" "^$"
    "${CLI}" run-component "${new_sensor}" read_count "${sensor_image}" 101)
run(1 "" "E_COMPONENT_ABI.*signature"
    "${CLI}" run-component "${old_sensor}" read_count "${sensor_image}" 5)
# Array wire stride is three bytes per UInt[24], independent of native alignment.
set(rows "${dir}/rows.lang")
set(rows_image "${dir}/rows.nlang")
file(WRITE "${rows}" [=[function reverse(rows: List[Array[UInt[24], 3]]) -> List[Array[UInt[24], 3]]:
    return rows[::-1]
]=])
set(input "[Array(1,2,3),Array(4,5,16777215)]")
set(output "[Array[UInt[24], 3](4, 5, 16777215), Array[UInt[24], 3](1, 2, 3)]\n")
foreach(mode run jit)
    run(0 "${output}" "^$" "${CLI}" "${mode}" "${rows}" reverse "${input}")
endforeach()
run(0 "" "^$" "${CLI}" build-component "${rows}" reverse "${rows_image}")
run(0 "${output}" "^$" "${CLI}" run-component "${rows}" reverse "${rows_image}" "${input}")
# Competing task errors carry mixed dynamic values across the component boundary.
set(tasks "${CMAKE_CURRENT_LIST_DIR}/fixtures/task_payloads.lang")
set(task_image "${dir}/tasks.nlang")
run(0 "" "^$" "${CLI}" build-component "${tasks}" collect "${task_image}")
set(left [=[[(123456789012345678901234567890,"ёж",Some(hex:00ff),'🙂'),(-1,"",None,'я')]]=])
set(right [=[[(0,"second",Some(hex:),'z')]]=])
set(first_error [=[Err(error = [(-1, "", Option[Bytes].None, 'я'), (123456789012345678901234567890, "ёж", Option[Bytes].Some(value = b"\x00\xff"), '🙂')])]=])
set(second_error [=[Err(error = [(0, "second", Option[Bytes].Some(value = b""), 'z')])]=])
foreach(a false true)
    foreach(b false true)
        if(a)
            set(result "${first_error}")
        elseif(b)
            set(result "${second_error}")
        else()
            set(result "Ok(value = 3)")
        endif()
        set(output "Result[UInt[64], List[(Int, Text, Option[Bytes], Char)]].${result}\n")
        foreach(mode run jit)
            run(0 "${output}" "^$" "${CLI}" "${mode}" "${tasks}" collect "${left}" "${right}" ${a} ${b})
        endforeach()
        run(0 "${output}" "^$" "${CLI}" run-component "${tasks}" collect "${task_image}" "${left}" "${right}" ${a} ${b})
    endforeach()
endforeach()
file(REMOVE_RECURSE "${dir}")
