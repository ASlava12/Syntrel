#ifndef SYNTREL_CONSOLE_RUNTIME_H
#define SYNTREL_CONSOLE_RUNTIME_H
#include "lang/native_abi.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Stack-owned per invocation; no runtime allocation, OS calls, or LLVM. */
typedef struct syntrel_console_context {
    const syntrel_console_sink* sink;
    uint64_t remaining;
    uint64_t accepted;
    void* written;
} syntrel_console_context;
enum syntrel_console_status {
    SYNTREL_CONSOLE_OK=0, SYNTREL_CONSOLE_UNAVAILABLE=1, SYNTREL_CONSOLE_FAILED=2,
    SYNTREL_CONSOLE_BUDGET=3, SYNTREL_CONSOLE_BAD_SINK=4
};
void syntrel_console_init(syntrel_console_context*,const syntrel_console_sink*,uint64_t,void*);
int32_t syntrel_console_write_to(syntrel_console_context*,uint32_t stream,const uint8_t*,uint64_t,int32_t line,uint64_t* progress);
int32_t syntrel_console_write(syntrel_console_context*,const uint8_t*,uint64_t,int32_t line,uint64_t* progress);
#ifdef __cplusplus
}
#endif
#endif
