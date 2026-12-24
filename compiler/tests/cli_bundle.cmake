string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/new-lang-bundle-${id}")
file(MAKE_DIRECTORY "${dir}/outside" "${dir}/source")
function(fail explanation)
    file(REMOVE_RECURSE "${dir}")
    message(FATAL_ERROR "${explanation}")
endfunction()
function(run status output errors)
    execute_process(COMMAND ${ARGN} WORKING_DIRECTORY "${dir}/outside"
                    RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        fail("${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
set(src "${dir}/source")
set(original "${dir}/first bundle")
set(bundle "${dir}/relocated bundle")
set(failed "${dir}/failed bundle")
file(WRITE "${src}/report.lang" [=[@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    for value in args:
        console.write_line(value)?
    return Ok(ExitStatus(7))
]=])
file(WRITE "${src}/script.lang" [=[val message = "profile stopped"
assert message.scalar_length() == 0, "intentional failure"
]=])
file(WRITE "${src}/typed.lang" [=[enum Problem:
    Broken

@entry
function main() -> Result[Unit, Problem]:
    return Err(Problem.Broken)
]=])
file(WRITE "${src}/invalid.lang" [=[function helper() -> Unit:
    return ()
]=])

run(1 "" "E_ARGUMENT.*duplicate" "${CLI}" build-bundle "${failed}"
    "report=${src}/report.lang" "report=${src}/report.lang")
run(1 "" "E_ARGUMENT.*profile name" "${CLI}" build-bundle "${failed}" "../bad=${src}/report.lang")
run(1 "" "E_ENTRY" "${CLI}" build-bundle "${failed}" "report=${src}/report.lang" "broken=${src}/invalid.lang")
file(GLOB staging LIST_DIRECTORIES true "${dir}/.new-lang-link*")
if(staging OR EXISTS "${failed}")
    fail("failed build published a partial bundle or left staging files: ${staging}")
endif()
run(0 "" "^$" "${CLI}" build-bundle "${original}"
    "report=${src}/report.lang" "script=${src}/script.lang" "typed=${src}/typed.lang")
run(1 "" "E_IO.*new directory" "${CLI}" build-bundle "${original}" "report=${src}/typed.lang")
run(0 "" "^$" "${CLI}" build-bundle "${dir}/other" "report=${src}/typed.lang")
set(limited "${dir}/limited")
foreach(option --process-attempts --wall-ms --output-timeout-ms --output-bytes --file-io-bytes --steps --list-elements)
    run(1 "" "E_ARGUMENT" "${CLI}" build-bundle ${option} 1 ${option} 2 "${limited}" "report=${src}/report.lang")
endforeach()
foreach(option --wall-ms --output-timeout-ms)
    foreach(amount 0 4294967296)
        run(1 "" "E_ARGUMENT" "${CLI}" build-bundle ${option} ${amount} "${limited}" "report=${src}/report.lang")
    endforeach()
endforeach()
run(0 "" "^$" "${CLI}" build-bundle --list-elements 1 --wall-ms 5000 --output-bytes 3 "${limited}"
    "report=${src}/report.lang" "typed=${src}/typed.lang")
run(7 "aa\n" "^$" "${limited}/run" report aa)
run(1 "" "E_LIMIT.*List" "${limited}/run" report a b)
run(1 "" "E_LIMIT.*console" "${limited}/run" report abc)
run(1 "" "E_ENTRY_ERR.*Problem[.]Broken" "${limited}/run" typed)
run(0 "" "^$" "${CLI}" build-bundle --steps 1 "${dir}/steps" "report=${src}/report.lang")
run(1 "" "E_LIMIT.*step" "${dir}/steps/run" report aa)
file(REMOVE_RECURSE "${src}")
file(RENAME "${original}" "${bundle}")
file(CREATE_LINK "${bundle}/run" "${dir}/outside/alias" SYMBOLIC)

run(7 "--\naé😀\n" "^$" "./alias" report -- "aé😀")
execute_process(COMMAND "${CMAKE_COMMAND}" -E env "PATH=${dir}/outside:$ENV{PATH}" alias report "" x
    WORKING_DIRECTORY "${dir}/outside" RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
if(NOT status STREQUAL "7" OR NOT out STREQUAL "\nx\n" OR NOT err STREQUAL "")
    fail("PATH invocation lost empty argument or failed to resolve package: ${status} [${out}] [${err}]")
endif()
run(1 "" "E_ASSERT.*intentional failure.*script[.]lang:2:" "${bundle}/run" script)
run(1 "" "E_ENTRY_ERR.*Problem[.]Broken" "${bundle}/run" typed)

if(HOST_APPLE)
    set(extension dylib)
    find_program(inspect otool REQUIRED)
    set(inspect_args -L)
    set(nm_args -gU)
else()
    set(extension so)
    find_program(inspect ldd REQUIRED)
    set(nm_args -D --defined-only)
endif()
execute_process(COMMAND "${inspect}" ${inspect_args} "${bundle}/run"
    RESULT_VARIABLE status OUTPUT_VARIABLE dependencies ERROR_VARIABLE err TIMEOUT 10)
if(NOT status STREQUAL "0" OR dependencies MATCHES "LLVM|components/|[/ \t][012][.]${extension}")
    fail("launcher has unexpected startup dependencies [${dependencies}] [${err}]")
endif()
execute_process(COMMAND "${NM}" ${nm_args} "${bundle}/components/0.${extension}"
    RESULT_VARIABLE status OUTPUT_VARIABLE exports ERROR_VARIABLE err TIMEOUT 10)
string(REGEX MATCHALL "[^\n]+" exported_lines "${exports}")
list(LENGTH exported_lines export_count)
if(NOT status STREQUAL "0" OR NOT export_count EQUAL 2
    OR NOT exports MATCHES "new_lang_bundle_entry_v1\n" OR NOT exports MATCHES "new_lang_bundle_info_v2\n")
    fail("process component has unexpected exports [${exports}] [${err}]")
endif()

# Same source and profile name, different policy. A replacement must not
# silently remove the deadline or raise the output budget.
file(REMOVE "${limited}/components/0.${extension}")
file(COPY_FILE "${bundle}/components/0.${extension}" "${limited}/components/0.${extension}")
run(1 "" "E_COMPONENT_ABI.*does not match profile" "${limited}/run" report aa)

file(RENAME "${bundle}/components/1.${extension}" "${dir}/script.${extension}")
run(7 "still available\n" "^$" "${bundle}/run" report "still available")
run(1 "" "E_COMPONENT_LOAD" "${bundle}/run" script)
file(COPY_FILE "${dir}/script.${extension}" "${bundle}/components/1.${extension}")
file(RENAME "${bundle}/components/0.${extension}" "${dir}/report.${extension}")
file(COPY_FILE "${dir}/script.${extension}" "${bundle}/components/0.${extension}")
run(1 "" "E_COMPONENT_ABI.*does not match profile" "${bundle}/run" report)
file(REMOVE "${bundle}/components/0.${extension}")
file(COPY_FILE "${dir}/other/components/0.${extension}" "${bundle}/components/0.${extension}")
run(1 "" "E_COMPONENT_ABI.*does not match profile" "${bundle}/run" report)
file(REMOVE_RECURSE "${bundle}/components")
run(2 "" "E_PROFILE.*report, script, typed" "${bundle}/run")
run(2 "" "E_PROFILE.*report, script, typed" "${bundle}/run" "../../outside/alias")

if(ARCH MATCHES "^(arm64|aarch64)$" OR (ARCH MATCHES "^(x86_64|AMD64)$" AND NOT HOST_APPLE))
    set(cpu_bundle "${dir}/cpu")
    set(profile "${dir}/arithmetic.lang")
    file(WRITE "${profile}" [=[function byte(value: UInt[64]) -> Saturating[UInt[8]]:
    return match value.try_as::[Saturating[UInt[8]]]():
        case Ok(n):
            n
        case Err(_):
            255 as Saturating[UInt[8]]

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    val count = args.length()
    val size = args[0].scalar_length()
    val sum = byte(count) + byte(size)
    val a = count as Wrapping[UInt[128]]
    val b = size as Wrapping[UInt[128]]
    console.write_line(f"{sum} {a * b}")?
    return Ok(ExitStatus(7))
]=])
    if(ARCH MATCHES "^(arm64|aarch64)$")
        set(isa aarch64-cssc)
        set(instruction "[ \t]umin[ \t]+[wx][0-9]+,")
    else()
        set(isa x86-64-v3)
        set(instruction "[ \t]mulxq?[ \t]")
    endif()
    run(0 "" "^$" "${CLI}" build-bundle --wall-ms 5000 --cpu-specialized --output-timeout-ms 500 "${cpu_bundle}" "calc=${profile}")
    file(REMOVE "${profile}")
    set(base "${cpu_bundle}/components/0.${extension}")
    set(specialized "${cpu_bundle}/components/0.${isa}.${extension}")
    if(NOT EXISTS "${base}" OR NOT EXISTS "${specialized}")
        fail("missing baseline or ${isa} code image")
    endif()
    if(EXISTS "${LLVM_OBJDUMP}")
        execute_process(COMMAND "${LLVM_OBJDUMP}" -d "${specialized}"
            RESULT_VARIABLE tool_status OUTPUT_VARIABLE assembly ERROR_VARIABLE tool_error TIMEOUT 20)
        if(NOT tool_status STREQUAL "0" OR NOT assembly MATCHES "${instruction}")
            fail("LLVM disassembly did not show a ${isa} instruction: ${tool_status} ${tool_error}")
        endif()
        execute_process(COMMAND "${LLVM_OBJDUMP}" -d "${base}"
            RESULT_VARIABLE tool_status OUTPUT_VARIABLE assembly ERROR_VARIABLE tool_error TIMEOUT 20)
        if(NOT tool_status STREQUAL "0" OR assembly MATCHES "${instruction}")
            fail("LLVM disassembly of the baseline did not stay portable: ${tool_status} ${tool_error}")
        endif()
    endif()

    run(7 "8 12\n" "^$" "${cpu_bundle}/run" calc abcdef other)
    run(7 "8 12\n" "^$" "${cpu_bundle}/run" --portable calc abcdef other)
    # A launcher option after the profile is an ordinary program argument.
    run(7 "12 20\n" "^$" "${cpu_bundle}/run" calc --portable other)
    file(RENAME "${base}" "${dir}/base.${extension}")
    run(1 "" "E_COMPONENT_LOAD.*0[.]${extension}" "${cpu_bundle}/run" --portable calc abcdef other)
    execute_process(COMMAND "${cpu_bundle}/run" calc abcdef other
        RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
    if(status STREQUAL "7" AND out STREQUAL "8 12\n" AND err STREQUAL "")
        # This CPU advertises support. The generic component was not opened.
        set(cpu_supported TRUE)
    elseif(status STREQUAL "1" AND out STREQUAL "" AND err MATCHES "E_COMPONENT_LOAD.*0[.]${extension}")
        set(cpu_supported FALSE)
    else()
        fail("automatic selection without generic image returned ${status} [${out}] [${err}]")
    endif()
    file(RENAME "${dir}/base.${extension}" "${base}")
    file(RENAME "${specialized}" "${dir}/fast.${extension}")
    run(7 "8 12\n" "^$" "${cpu_bundle}/run" --portable calc abcdef other)
    if(cpu_supported)
        run(1 "" "E_COMPONENT_LOAD.*0[.]${isa}[.]${extension}" "${cpu_bundle}/run" calc abcdef other)
    else()
        run(7 "8 12\n" "^$" "${cpu_bundle}/run" calc abcdef other)
    endif()
    file(REMOVE "${base}")
    file(COPY_FILE "${dir}/fast.${extension}" "${base}")
    run(1 "" "E_COMPONENT_ABI.*wrong CPU variant" "${cpu_bundle}/run" --portable calc abcdef other)
endif()

file(REMOVE_RECURSE "${dir}")
