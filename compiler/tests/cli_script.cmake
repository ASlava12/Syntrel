string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(tmp "${BUILD_ROOT}/new-lang-script-${id}")
file(MAKE_DIRECTORY "${tmp}")
function(fail message)
    file(REMOVE_RECURSE "${tmp}")
    message(FATAL_ERROR "${message}")
endfunction()
function(run expected expected_out expected_err)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "${expected}" OR NOT out STREQUAL "${expected_out}" OR NOT err MATCHES "${expected_err}")
        fail("Expected ${expected}; command ${ARGN}: got ${status}\n${out}\n${err}")
    endif()
endfunction()
string(ASCII 255 invalid)
set(out "${tmp}/script")
foreach(mode start start-jit)
    run(0 "Hello, world!\n" "^$" "${CLI}" "${mode}" "${SCRIPT}" "${invalid}")
endforeach()
run(0 "" "^$" "${CLI}" build "${SCRIPT}" "${out}")
run(0 "Hello, world!\n" "^$" "${out}" "${invalid}")
set(src "${tmp}/root.lang")
file(WRITE "${src}" [=[
defer:
    ignore console.write_line("cleanup")
ignore console.write_line("before")
function failed() -> Result[Int, Bool]:
    return Err(true)
val number = failed()?
assert false
function ordinary() -> Int:
    return 42
]=])
foreach(mode start start-jit)
    run(1 "before\ncleanup\n" "E_ENTRY_ERR.*Bool" "${CLI}" "${mode}" "${src}")
endforeach()
foreach(mode run jit)
    run(0 "42\n" "^$" "${CLI}" "${mode}" "${src}" ordinary)
    run(1 "" "E_FUNCTION.*root script" "${CLI}" "${mode}" "${src}" "<script>")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(1 "before\ncleanup\n" "E_ENTRY_ERR.*Bool" "${out}")
file(WRITE "${src}" "pass\n")
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "" "^$" "${out}")

run(0 "Count: 3, sum: 17\n" "^$" "${CLI}" start "${FORMATTED}")
run(0 "Count: 3, sum: 17\n" "^$" "${CLI}" start-jit "${FORMATTED}")
run(0 "" "^$" "${CLI}" build "${FORMATTED}" "${out}")
run(0 "Count: 3, sum: 17\n" "^$" "${out}")

# The inner Bool error must not enter the script's ConsoleError set.
file(WRITE "${src}" [=[
function failed() -> Result[Int, Bool]:
    return Err(true)

val local = do -> Result[Int, Bool]:
    val n = failed()?
    Ok(n)
match local:
    case Err(true):
        console.write_line("handled")?
    case _:
        assert false
]=])
foreach(mode start start-jit)
    run(0 "handled\n" "^$" "${CLI}" "${mode}" "${src}")
endforeach()
run(0 "" "^$" "${CLI}" build "${src}" "${out}")
run(0 "handled\n" "^$" "${out}")
# The inferred type set must not change the process diagnostic or drop
# ConsoleError's byte count. Exercise each member with the same shape.
foreach(failure missing console scalar ok)
    file(WRITE "${src}" "val mode = \"${failure}\"\n")
    file(APPEND "${src}" "val path = \"${tmp}/missing.txt\"\n" [=[
function output(fail: Bool) -> Result[Unit, ConsoleError]:
    if fail:
        return Err(ConsoleError.WriteFailed(37))
    return Ok(())

function custom(fail: Bool) -> Result[Unit, Text]:
    if fail:
        return Err("details")
    return Ok(())

defer:
    ignore stdout.write_line("cleanup")
custom(mode == "scalar")?
if mode == "missing":
    ignore files.read_text(path)?
output(mode == "console")?
stdout.write_line("done")?
]=])
    set(status 1)
    set(expected "cleanup\n")
    if(failure STREQUAL "missing")
        set(message "Err[(]FileError.NotFound[)]")
    elseif(failure STREQUAL "console")
        set(message "Err[(]ConsoleError.WriteFailed[(]written = 37[)][)]")
    elseif(failure STREQUAL "scalar")
        set(message "Err[(]Text[)]")
    else()
        set(status 0)
        set(expected "done\ncleanup\n")
        set(message "^$")
    endif()
    foreach(mode start start-jit)
        run("${status}" "${expected}" "${message}" "${CLI}" "${mode}" "${src}")
    endforeach()
    run(0 "" "^$" "${CLI}" build "${src}" "${out}")
    run("${status}" "${expected}" "${message}" "${out}")
endforeach()
file(REMOVE_RECURSE "${tmp}")
