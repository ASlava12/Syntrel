string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(tmp "${BUILD_ROOT}/syntrel-cli-big-aot-${id}")
file(MAKE_DIRECTORY "${tmp}")
function(run_checked)
    execute_process(COMMAND ${ARGV} RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "0")
        file(REMOVE_RECURSE "${tmp}")
        message(FATAL_ERROR "Command failed: ${ARGV}\n${out}\n${err}")
    endif()
endfunction()
run_checked("${CLI}" emit-object "${SOURCE}" factorial "${tmp}/factorial.o")
file(WRITE "${tmp}/driver.cpp" [=[
#include <lang/native_abi.h>
#include <cstring>
#include <cstdio>
int main() {
    const uint8_t args[]={6,0,0,0,30};
    const uint8_t expected[]={109,0,0,0,0,0,0,0x54,0xdd,0xf5,0x5d,0x86,0x96,0x0f,0x37,0xf6,0x13,0x0d};
    uint8_t output[64]; std::memset(output,0x55,sizeof output);
    uint32_t site=99; uint64_t peak=0;
    int32_t status=syntrel_entry_big(args,sizeof args,output,sizeof output,1000000,1024,65536,56,&peak,&site);
    if (status || site || std::memcmp(output,expected,sizeof expected)) {
        std::fprintf(stderr,"status=%d site=%u or incorrect 109-bit result\n",status,site);
        return 1;
    }
    if (peak!=56) {
        std::fprintf(stderr,"unexpected factorial peak: %llu bytes\n",static_cast<unsigned long long>(peak));
        return 3;
    }
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0x55) return 2;
    // Actual machine-code result 30!, not a compiler- or interpreter-side value.
    std::puts("native factorial(30): exact 109-bit result");
    return 0;
}
]=])
run_checked("${CXX}" -I "${INCLUDE_DIR}" "${tmp}/driver.cpp" "${tmp}/factorial.o" "${RUNTIME}" -o "${tmp}/factorial")
run_checked("${tmp}/factorial")
file(SIZE "${tmp}/factorial.o" object_bytes)
file(SIZE "${tmp}/factorial" executable_bytes)
file(REMOVE_RECURSE "${tmp}")
message(STATUS "Int source -> standalone native executable passed; object ${object_bytes} B, executable ${executable_bytes} B")
