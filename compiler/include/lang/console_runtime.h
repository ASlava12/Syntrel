#ifndef NEW_LANG_CONSOLE_RUNTIME_H
#define NEW_LANG_CONSOLE_RUNTIME_H
#include "lang/native_abi.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Stack-owned per invocation; no runtime allocation, OS calls, or LLVM. */
typedef struct new_lang_console_context {
    const new_lang_console_sink* sink;
    uint64_t remaining;
    uint64_t accepted;
    void* written;
} new_lang_console_context;
enum new_lang_console_status {
    NEW_LANG_CONSOLE_OK=0, NEW_LANG_CONSOLE_UNAVAILABLE=1, NEW_LANG_CONSOLE_FAILED=2,
    NEW_LANG_CONSOLE_BUDGET=3, NEW_LANG_CONSOLE_BAD_SINK=4
};
void new_lang_console_init(new_lang_console_context*,const new_lang_console_sink*,uint64_t,void*);
int32_t new_lang_console_write_to(new_lang_console_context*,uint32_t stream,const uint8_t*,uint64_t,int32_t line,uint64_t* progress);
int32_t new_lang_console_write(new_lang_console_context*,const uint8_t*,uint64_t,int32_t line,uint64_t* progress);
#ifdef __cplusplus
}
#endif
#endif
