string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/new-lang-float-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status output errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
set(source "${dir}/float.lang")
file(WRITE "${source}" [=[function average(a: Float[32], b: Float[32]) -> Float[32]:
    var total = a + b
    total /= 2.0
    return total

function root(x: Float[32]) -> Float[32]:
    return x ** 0.5

function inspect(x: Float[64]) -> (Bool, Bool, Bool, Float[64]):
    val items = [x]
    return (items == items, [+0.0] == [-0.0], x <= x, 1.0 / -0.0)

function first[T](left: T, right: T) -> T:
    return left

function inferred(x: Float[32]) -> Bool:
    val from_call = first(0.1 + 0.2, x)
    return from_call == x and (0.1 + 0.2) == x and x == (0.1 + 0.2)

@entry
function main() -> ExitStatus:
    assert average(12.5, 3.5) == 8.0
    assert root(9.0) == 3.0
    val precise: Float[32] = 1.0000000596046448
    assert precise > 1.0
    assert inferred(0.1 + 0.2)
    assert 0x1e + 2 == 32
    assert 1.2_5e+1 == 12.5
    return ExitStatus(7)
]=])
foreach(mode run jit)
    run(0 "8.0\n" "^$" "${CLI}" "${mode}" "${source}" average 12.5 3.5)
    run(0 "(false, true, false, -inf)\n" "^$" "${CLI}" "${mode}" "${source}" inspect nan)
endforeach()
run(7 "" "^$" "${CLI}" start "${source}")
run(7 "" "^$" "${CLI}" start-jit "${source}")
run(0 "" "^$" "${CLI}" build "${source}" "${dir}/entry")
run(0 "" "^$" "${CLI}" build-component "${source}" average "${dir}/average.lib")
run(0 "8.0\n" "^$" "${CLI}" run-component "${source}" average "${dir}/average.lib" 12.5 3.5)
run(0 "" "^$" "${CLI}" build-component "${source}" root "${dir}/root.lib")
run(0 "3.0\n" "^$" "${CLI}" run-component "${source}" root "${dir}/root.lib" 9.0)
run(0 "" "^$" "${CLI}" build-bundle "${dir}/bundle" "float=${source}")
file(REMOVE "${source}")
run(7 "" "^$" "${dir}/entry")
run(7 "" "^$" "${dir}/bundle/run" float)

file(WRITE "${source}" "function f() -> Float[32]:\n    return 3.9e38\n")
run(1 "" "E_LITERAL.*overflows Float" "${CLI}" check "${source}")
file(WRITE "${source}" "val n = f\"{1.25e+}\"\n")
run(1 "" "E_LITERAL.*decimal digit" "${CLI}" check "${source}")
file(WRITE "${source}" "function f() -> Int:\n    return 4 / 2\n")
run(1 "" "E_TYPE.*use // for integer division" "${CLI}" check "${source}")
file(WRITE "${source}" "function f(x: Float[32]) -> Float[32]:\n    return x + 1\n")
run(1 "" "E_TYPE.*Float" "${CLI}" check "${source}")
file(WRITE "${source}" "val n = 1.e+3\n")
run(1 "" "E_LITERAL.*decimal digit" "${CLI}" check "${source}")
file(WRITE "${source}" "val n = 1.0.2\n")
run(1 "" "E_LITERAL.*trailing" "${CLI}" check "${source}")
file(WRITE "${source}" "val n = 01.0\n")
run(1 "" "E_LITERAL.*leading zero" "${CLI}" check "${source}")
file(WRITE "${source}" "val n = 0x1.2\n")
run(1 "" "E_LITERAL.*non-decimal" "${CLI}" check "${source}")
file(REMOVE_RECURSE "${dir}")
