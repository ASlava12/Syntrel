#ifndef SYNTREL_PROCESS_ABI_H
#define SYNTREL_PROCESS_ABI_H
#define SYNTREL_PROCESS_ABI_VERSION 1
#include "lang/native_abi.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Separate executable/launch ABI. Not an ordinary function result buffer.
 * Arguments are the canonical packed List[Text] (or zero bytes for a
 * parameterless entry). Limits are the process defaults compiled into
 * the artifact. Valid, writable outcome and error_site are distinct.
 * SYNTREL_OK covers normal completion including language Err; any
 * other status is critical, leaves outcome untouched, and selects a
 * one-based diagnostic site or zero for a wrapper-level error. */
enum { SYNTREL_PROCESS_SUCCESS=0, SYNTREL_PROCESS_ERR=1 };
enum { SYNTREL_PROCESS_ARGV=1, SYNTREL_PROCESS_CONSOLE=2, SYNTREL_PROCESS_CONSOLE_ERROR=4, SYNTREL_PROCESS_TRACE=8,
       SYNTREL_PROCESS_TEST=16 /* private test suite: one native uint32_t selector instead of argv */ };
typedef struct syntrel_process_outcome {
    uint32_t kind;
    uint32_t detail; /* success: ExitStatus; Err: enum tag or UINT32_MAX */
    uint64_t written; /* only ConsoleError.WriteFailed; otherwise zero */
} syntrel_process_outcome;
typedef int32_t (*syntrel_process_entry_fn)(const uint8_t*,uint64_t,syntrel_process_outcome*,
                                             uint32_t*,const syntrel_console_sink*);
int32_t syntrel_process_entry(const uint8_t*,uint64_t,syntrel_process_outcome*,
                               uint32_t*,const syntrel_console_sink*);

/* Constant native-layout metadata belonging to the executable, never to
 * serialized language values. String data has a length, not a C-string
 * contract. All metadata pointers have artifact lifetime. */
typedef struct syntrel_process_text {
    const char* data;
    uint64_t size;
} syntrel_process_text;
typedef struct syntrel_process_site {
    syntrel_process_text file;
    uint64_t begin,line,column; /* line=0 if only byte coordinates available */
    syntrel_process_text arithmetic;
    syntrel_process_text diagnostic;
} syntrel_process_site;
typedef struct syntrel_process_metadata {
    uint32_t flags,variant_count,site_count,output_timeout_ms; /* formerly reserved, zero preserves blocking writes */
    syntrel_process_text error_type;
    const syntrel_process_text* variants;
    const syntrel_process_site* sites;
    syntrel_process_site entry;
} syntrel_process_metadata;
extern const syntrel_process_metadata syntrel_process_info;
#ifdef __cplusplus
}
static_assert(sizeof(syntrel_process_outcome)==16 &&
    offsetof(syntrel_process_outcome,detail)==4 && offsetof(syntrel_process_outcome,written)==8);
static_assert(sizeof(void*)!=8 || (sizeof(syntrel_process_text)==16 && sizeof(syntrel_process_site)==72 &&
    offsetof(syntrel_process_metadata,entry)==48 && sizeof(syntrel_process_metadata)==120));
namespace lang {
inline bool valid_process_outcome(syntrel_process_outcome result,bool has_error,size_t variants,bool console_error) {
    if (result.kind==SYNTREL_PROCESS_SUCCESS) return result.detail<=255 && !result.written;
    if (result.kind!=SYNTREL_PROCESS_ERR || !has_error ||
        (variants?result.detail>=variants:result.detail!=UINT32_MAX)) return false;
    return !result.written || (console_error && result.detail==1);
}
}
#endif
#endif
