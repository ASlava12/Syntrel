string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(tmp "${BUILD_ROOT}/new-lang-cli-list-aot-${id}")
file(MAKE_DIRECTORY "${tmp}")
function(run_checked)
    execute_process(COMMAND ${ARGV} RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "0")
        file(REMOVE_RECURSE "${tmp}")
        message(FATAL_ERROR "Command failed: ${ARGV}\n${out}\n${err}")
    endif()
endfunction()
run_checked("${CLI}" emit-object "${SOURCE}" fixed "${tmp}/fixed.o")
file(WRITE "${tmp}/driver.cpp" [=[
#include <lang/native_abi.h>
#include <cstring>
#include <cstdio>
int main() {
    const uint8_t expected[]={3,0,0,0,0,0,0,0,0,1,42};
    uint8_t output[32],saved[32];
    std::memset(output,0x55,sizeof output);
    std::memcpy(saved,output,sizeof output);
    uint32_t site=99; uint64_t list=0,work=0;
    // Link only liblang_list_runtime: no LLVM, BigInt or Blob runtime.
    int32_t code=new_lang_entry_lists(nullptr,0,output,sizeof output,1000,16,0,0,0,0,8,1024,1024,
        nullptr,nullptr,&list,&work,&site);
    if (code || site || !list || !work || std::memcmp(output,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0x55) return 2;
    std::memcpy(output,saved,sizeof output);
    code=new_lang_entry_lists(nullptr,0,output,sizeof expected-1,1000,16,0,0,0,0,8,1024,1024,
        nullptr,nullptr,&list,&work,&site);
    if (code!=NEW_LANG_OUTPUT_SIZE || site || std::memcmp(output,saved,sizeof output)) return 3;
    std::puts("native fixed List: [0, 1, 42], checked output capacity");
    return 0;
}
]=])
run_checked("${CXX}" -I "${INCLUDE_DIR}" "${tmp}/driver.cpp" "${tmp}/fixed.o" "${RUNTIME}" -o "${tmp}/fixed")
run_checked("${tmp}/fixed")
file(SIZE "${tmp}/fixed.o" object_bytes)
file(SIZE "${tmp}/fixed" executable_bytes)
file(REMOVE_RECURSE "${tmp}")
message(STATUS "List source -> standalone native executable passed; object ${object_bytes} B, executable ${executable_bytes} B")
