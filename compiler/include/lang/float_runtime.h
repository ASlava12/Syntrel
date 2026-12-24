#ifndef NEW_LANG_FLOAT_RUNTIME_H
#define NEW_LANG_FLOAT_RUNTIME_H
#include "lang/native_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct new_lang_float_scope {
    uint64_t control,status;
    const new_lang_console_sink* caller_sink;
    new_lang_console_sink relay;
} new_lang_float_scope;

const new_lang_console_sink* new_lang_float_enter(new_lang_float_scope*,const new_lang_console_sink*);
void new_lang_float_leave(new_lang_float_scope*);
uint64_t new_lang_float_pow(uint64_t base,uint64_t exponent,uint32_t width);

enum {
    NEW_LANG_FLOAT_TEXT_OK=0, NEW_LANG_FLOAT_TEXT_INVALID=1, NEW_LANG_FLOAT_TEXT_RANGE=2,
    NEW_LANG_FLOAT_TEXT_TOO_LONG=3, NEW_LANG_FLOAT_TEXT_INTERNAL=4,
    NEW_LANG_FLOAT_TEXT_MAX_INPUT=4096, NEW_LANG_FLOAT_TEXT_CAPACITY=32
};
/* Width is 32 or 64. Parse preserves out on failure. Format requires
 * CAPACITY bytes of writable space and returns the length (zero on error). */
int32_t new_lang_float_parse(const uint8_t* input,uint64_t size,uint32_t width,uint64_t* out);
uint32_t new_lang_float_format(uint64_t bits,uint32_t width,uint8_t* output);

#ifdef __cplusplus
}
#endif
#endif
