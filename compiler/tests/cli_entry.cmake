string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(tmp "${BUILD_ROOT}/syntrel-cli-entry-${id}")
file(MAKE_DIRECTORY "${tmp}")
function(expect_status expected pattern)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "${expected}" OR NOT "${err}" MATCHES "${pattern}" OR NOT "${out}" STREQUAL "")
        file(REMOVE_RECURSE "${tmp}")
        message(FATAL_ERROR "Expected status ${expected}, got ${status}: ${ARGN}\n${out}\n${err}")
    endif()
endfunction()
file(WRITE "${tmp}/args.lsyn" [=[
@entry
function selected(args: List[Text]) -> Result[ExitStatus, Text]:
    if args.length() != 3:
        return Err("count")
    if args[0] != "кириллица" or args[1] != "--" or args[2] != "":
        return Err("value")
    return Ok(ExitStatus(255))
]=])
file(WRITE "${tmp}/unit.lsyn" "@entry\nfunction selected():\n    pass\n")
file(WRITE "${tmp}/no-entry.lsyn" "function main():\n    pass\n")
string(ASCII 255 invalid)
foreach(mode start start-jit)
    # ARGN expansion in the helper may drop empty list elements; run this case directly.
    execute_process(COMMAND "${CLI}" "${mode}" "${tmp}/args.lsyn" "кириллица" "--" ""
        RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "255" OR NOT out STREQUAL "" OR NOT err STREQUAL "")
        file(REMOVE_RECURSE "${tmp}")
        message(FATAL_ERROR "Argument preservation failed: ${mode} (${status}) ${out} ${err}")
    endif()
    expect_status(1 "E_ENTRY_ERR.*Text" "${CLI}" "${mode}" "${tmp}/args.lsyn" foo)
    expect_status(1 "E_ARGUMENT" "${CLI}" "${mode}" "${tmp}/args.lsyn" "${invalid}")
    expect_status(0 "^$" "${CLI}" "${mode}" "${tmp}/unit.lsyn" ignored)
    expect_status(1 "E_ENTRY" "${CLI}" "${mode}" "${tmp}/no-entry.lsyn")
    expect_status(2 "^$" "${CLI}" "${mode}" "${SOURCE}")
    expect_status(0 "^$" "${CLI}" "${mode}" "${SOURCE}" --help)
endforeach()
# AOT selection still yields an ordinary packed ABI object, not an OS executable.
expect_status(0 "^$" "${CLI}" emit-entry "${SOURCE}" "${tmp}/entry.o")
foreach(level -O0 -O2)
    expect_status(0 "^$" "${CLI}" emit-process "${level}" --steps 20000 --output-bytes 256 "${tmp}/args.lsyn" "${tmp}/process.o")
    file(SIZE "${tmp}/process.o" size)
    if(size LESS 1)
        message(FATAL_ERROR "empty process object")
    endif()
endforeach()
expect_status(1 "E_ARGUMENT" "${CLI}" emit-process -O0 -O2 "${SOURCE}" "${tmp}/bad.o")
expect_status(1 "E_ARGUMENT" "${CLI}" emit-process -O3 "${SOURCE}" "${tmp}/bad.o")
expect_status(1 "E_ENTRY" "${CLI}" emit-process "${tmp}/no-entry.lsyn" "${tmp}/bad.o")
expect_status(1 "E_IO" "${CLI}" emit-process "${tmp}/unit.lsyn" "${tmp}/unit.lsyn")
if(UNIX)
    file(WRITE "${tmp}/driver.cpp" [=[
#include <lang/native_abi.h>
int main() {
    // List[Text] with one "--help" element, canonical little-endian wire.
    const uint8_t args[]={1,0,0,0,0,0,0,0,6,0,0,0,0,0,0,0,'-','-','h','e','l','p'};
    uint8_t out=99;
    uint32_t site=99;
    auto code=syntrel_entry_lists(args,sizeof args,&out,1,1000,16,1024,4096,1024,4096,16,4096,4096,
        nullptr,nullptr,nullptr,nullptr,&site);
    return code || site || out!=0;
}
]=])
    expect_status(0 "^$" "${CXX}" -I "${INCLUDE_DIR}" "${tmp}/driver.cpp" "${tmp}/entry.o" "${LIST_RUNTIME}" "${BLOB_RUNTIME}" "${BIG_RUNTIME}" -o "${tmp}/entry")
    expect_status(0 "^$" "${tmp}/entry")
    expect_status(0 "^$" "${CLI}" emit-object "${CMAKE_CURRENT_LIST_DIR}/fixtures/portable_values.lsyn" inspect "${tmp}/values.o")
    expect_status(0 "^$" "${CLI}" emit-entry "${CMAKE_CURRENT_LIST_DIR}/fixtures/byte_blocks.lsyn" "${tmp}/blocks.o")
    foreach(probe IN ITEMS values blocks)
        set(flags)
        if(probe STREQUAL "blocks")
            set(flags -DBYTE_BLOCKS)
        endif()
        expect_status(0 "^$" "${CXX}" ${flags} -I "${INCLUDE_DIR}" -x c++ "${CMAKE_CURRENT_LIST_DIR}/portable_values.c"
            -x none "${tmp}/${probe}.o" "${LIST_RUNTIME}" "${BLOB_RUNTIME}" "${BIG_RUNTIME}" -o "${tmp}/${probe}")
        expect_status(0 "^$" "${tmp}/${probe}")
    endforeach()
endif()
file(REMOVE_RECURSE "${tmp}")
