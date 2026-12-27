#ifndef SYNTREL_FLOAT_RUNTIME_H
#define SYNTREL_FLOAT_RUNTIME_H
#include "lang/native_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct syntrel_float_scope {
    uint64_t control,status;
    const syntrel_console_sink* caller_sink;
    syntrel_console_sink relay;
} syntrel_float_scope;

const syntrel_console_sink* syntrel_float_enter(syntrel_float_scope*,const syntrel_console_sink*);
void syntrel_float_leave(syntrel_float_scope*);
uint64_t syntrel_float_pow(uint64_t base,uint64_t exponent,uint32_t width);

enum {
    SYNTREL_FLOAT_TEXT_OK=0, SYNTREL_FLOAT_TEXT_INVALID=1, SYNTREL_FLOAT_TEXT_RANGE=2,
    SYNTREL_FLOAT_TEXT_TOO_LONG=3, SYNTREL_FLOAT_TEXT_INTERNAL=4,
    SYNTREL_FLOAT_TEXT_CAPACITY=32
};
/* Addressable byte span, independent of the normalized decimal buffer. */
#define SYNTREL_FLOAT_TEXT_MAX_INPUT PTRDIFF_MAX
/* Width is 32 or 64. Parse preserves out on failure. Format requires
 * CAPACITY bytes of writable space and returns the length (zero on error). */
int32_t syntrel_float_parse(const uint8_t* input,uint64_t size,uint32_t width,uint64_t* out);
uint32_t syntrel_float_format(uint64_t bits,uint32_t width,uint8_t* output);

#ifdef __cplusplus
}
#endif
#endif
