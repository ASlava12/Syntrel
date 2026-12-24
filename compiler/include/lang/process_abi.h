#ifndef NEW_LANG_PROCESS_ABI_H
#define NEW_LANG_PROCESS_ABI_H
#define NEW_LANG_PROCESS_ABI_VERSION 1
#include "lang/native_abi.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Separate executable/launch ABI. Not an ordinary function result buffer.
 * Arguments are the canonical packed List[Text] (or zero bytes for a
 * parameterless entry). Limits are the process defaults compiled into
 * the artifact. Valid, writable outcome and error_site are distinct.
 * NEW_LANG_OK covers normal completion including language Err; any
 * other status is critical, leaves outcome untouched, and selects a
 * one-based diagnostic site or zero for a wrapper-level error. */
enum { NEW_LANG_PROCESS_SUCCESS=0, NEW_LANG_PROCESS_ERR=1 };
enum { NEW_LANG_PROCESS_ARGV=1, NEW_LANG_PROCESS_CONSOLE=2, NEW_LANG_PROCESS_CONSOLE_ERROR=4, NEW_LANG_PROCESS_TRACE=8,
       NEW_LANG_PROCESS_TEST=16 /* private test suite: one native uint32_t selector instead of argv */ };
typedef struct new_lang_process_outcome {
    uint32_t kind;
    uint32_t detail; /* success: ExitStatus; Err: enum tag or UINT32_MAX */
    uint64_t written; /* only ConsoleError.WriteFailed; otherwise zero */
} new_lang_process_outcome;
typedef int32_t (*new_lang_process_entry_fn)(const uint8_t*,uint64_t,new_lang_process_outcome*,
                                             uint32_t*,const new_lang_console_sink*);
int32_t new_lang_process_entry(const uint8_t*,uint64_t,new_lang_process_outcome*,
                               uint32_t*,const new_lang_console_sink*);

/* Constant native-layout metadata belonging to the executable, never to
 * serialized language values. String data has a length, not a C-string
 * contract. All metadata pointers have artifact lifetime. */
typedef struct new_lang_process_text {
    const char* data;
    uint64_t size;
} new_lang_process_text;
typedef struct new_lang_process_site {
    new_lang_process_text file;
    uint64_t begin,line,column; /* line=0 if only byte coordinates available */
    new_lang_process_text arithmetic;
    new_lang_process_text diagnostic;
} new_lang_process_site;
typedef struct new_lang_process_metadata {
    uint32_t flags,variant_count,site_count,output_timeout_ms; /* formerly reserved, zero preserves blocking writes */
    new_lang_process_text error_type;
    const new_lang_process_text* variants;
    const new_lang_process_site* sites;
    new_lang_process_site entry;
} new_lang_process_metadata;
extern const new_lang_process_metadata new_lang_process_info;
#ifdef __cplusplus
}
static_assert(sizeof(new_lang_process_outcome)==16 &&
    offsetof(new_lang_process_outcome,detail)==4 && offsetof(new_lang_process_outcome,written)==8);
static_assert(sizeof(void*)!=8 || (sizeof(new_lang_process_text)==16 && sizeof(new_lang_process_site)==72 &&
    offsetof(new_lang_process_metadata,entry)==48 && sizeof(new_lang_process_metadata)==120));
namespace lang {
inline bool valid_process_outcome(new_lang_process_outcome result,bool has_error,size_t variants,bool console_error) {
    if (result.kind==NEW_LANG_PROCESS_SUCCESS) return result.detail<=255 && !result.written;
    if (result.kind!=NEW_LANG_PROCESS_ERR || !has_error ||
        (variants?result.detail>=variants:result.detail!=UINT32_MAX)) return false;
    return !result.written || (console_error && result.detail==1);
}
}
#endif
#endif
