string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/memory-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status output errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 120)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
set(probe "${dir}/memory.lsyn")
file(WRITE "${probe}" [=[function small() -> List[Text]:
    return ["ok"]

function probe() -> Int:
    var values: List[Int] = [1]
    values.append(2)
    assert "hello" == "hello"
    return values[1]

@entry
function main():
    assert probe() == 2
]=])
foreach(mode run jit)
    run(0 "[\"ok\"]\n" "^$" "${CLI}" "${mode}" --list-live-bytes 134217728 "${probe}" small)
endforeach()
function(check_limit option message)
    foreach(mode start start-jit)
        run(1 "" "E_LIMIT.*${message}" "${CLI}" "${mode}" "--${option}" 1 "${probe}")
    endforeach()
    foreach(mode run jit)
        run(1 "" "E_LIMIT.*${message}" "${CLI}" "${mode}" "--${option}" 1 "${probe}" probe)
    endforeach()
    run(0 "" "^$" "${CLI}" build "--${option}" 1 "${probe}" "${dir}/app")
    run(1 "" "E_LIMIT.*${message}" "${dir}/app")
endfunction()
check_limit(list-elements "List exceeds element budget")
check_limit(list-live-bytes "List live payload budget")
check_limit(list-work-bytes "List work budget")
check_limit(blob-bytes "Text/Bytes value exceeds byte budget")
check_limit(blob-live-bytes "Text/Bytes live payload budget")
# Exercise absent lists, either list alone and two aliases of one list.
# Check pressure on the first (absent) and second (present) iteration.
set(record "${CMAKE_CURRENT_LIST_DIR}/fixtures/optional_collections.lsyn")
foreach(limit 48 96 160)
    set(expected 1)
    set(pattern "E_LIMIT.*Text/Bytes live payload budget")
    if(limit EQUAL 160)
        set(expected 0)
        set(pattern "^$")
    endif()
    foreach(mode start start-jit)
        run(${expected} "" "${pattern}" "${CLI}" "${mode}" --blob-live-bytes ${limit} "${record}")
    endforeach()
    foreach(opt -O0 -O2)
        run(0 "" "^$" "${CLI}" build ${opt} --blob-live-bytes ${limit} "${record}" "${dir}/app")
        run(${expected} "" "${pattern}" "${dir}/app")
    endforeach()
endforeach()
run(1 "" "E_ARGUMENT" "${CLI}" start --list-elements 18446744073709551615 "${probe}")
run(1 "" "E_ARGUMENT" "${CLI}" start --blob-bytes 18446744073709551615 "${probe}")
run(1 "" "E_ARGUMENT" "${CLI}" repl --list-live-bytes 0)
run(1 "" "E_ARGUMENT" "${CLI}" start --list-elements 12 --list-elements 1 "${probe}")
foreach(mode start start-jit)
    run(1 "" "E_LIMIT.*List exceeds element budget" "${CLI}" "${mode}" --list-elements 65536 "${SOURCE}")
    run(0 "70000\n" "^$" "${CLI}" "${mode}" "${SOURCE}")
endforeach()
file(WRITE "${dir}/commands" ":limits list-elements 70000\n\n:quit\n")
execute_process(COMMAND "${CLI}" build --session --list-elements 65536 "${SOURCE}" "${dir}/session"
    INPUT_FILE "${dir}/commands" RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
if(NOT status STREQUAL "0" OR err OR NOT out MATCHES "executable linked, [0-9]+ object cache bytes, functions: [1-9][0-9]* reused, 0 generated" OR NOT out MATCHES "executable unchanged")
    message(FATAL_ERROR "list budget invalidated function bodies or left a stale wrapper [${out}] [${err}]")
endif()
run(0 "70000\n" "^$" "${dir}/session")
file(REMOVE_RECURSE "${dir}")
