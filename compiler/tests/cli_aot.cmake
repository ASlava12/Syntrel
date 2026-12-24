# Build a real executable from a .lang-produced object and a small C driver.
string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(tmp "${BUILD_ROOT}/new-lang-cli-aot-${id}")
file(MAKE_DIRECTORY "${tmp}")
function(run_checked)
    execute_process(COMMAND ${ARGV} RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "0")
        file(REMOVE_RECURSE "${tmp}")
        message(FATAL_ERROR "Command failed: ${ARGV}\n${out}\n${err}")
    endif()
endfunction()
run_checked("${CLI}" emit-object "${SOURCE}" add "${tmp}/add.o")
file(WRITE "${tmp}/driver.c" [=[
#include <lang/native_abi.h>
#include <stdio.h>
int main(void) {
    uint8_t args[8]={20,0,0,0,22,0,0,0}, output[4]={0};
    uint32_t site=99;
    int32_t status=new_lang_entry(args,8,output,4,100,10,&site);
    if (status || site || output[0]!=42 || output[1] || output[2] || output[3]) return 1;
    puts("42");
    return 0;
}
]=])
run_checked("${CC}" -I "${INCLUDE_DIR}" "${tmp}/driver.c" "${tmp}/add.o" -o "${tmp}/add")
run_checked("${tmp}/add")
file(REMOVE_RECURSE "${tmp}")
message(STATUS "Source -> native object -> linked executable returned expected 42")
