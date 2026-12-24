#ifndef NEW_LANG_BLOB_RUNTIME_H
#define NEW_LANG_BLOB_RUNTIME_H
#include <stdint.h>
#include "lang/native_abi.h"
#include "lang/payload_runtime.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Compiler-owned immutable storage handles. Logical charge is max(1,size)
 * per owned reference; physical bytes are shared until the last release. */
typedef struct new_lang_blob_context new_lang_blob_context;
typedef struct new_lang_blob new_lang_blob;
new_lang_blob_context* new_lang_blob_context_create(uint64_t value_limit,uint64_t live_limit);
void new_lang_blob_context_destroy(new_lang_blob_context*);
int32_t new_lang_blob_status(const new_lang_blob_context*);
uint64_t new_lang_blob_live(const new_lang_blob_context*);
uint64_t new_lang_blob_peak(const new_lang_blob_context*);
/* Borrowed domain for cross-kind List transactions. Context outlives every List. */
const new_lang_payload_domain* new_lang_blob_domain(new_lang_blob_context*);
uint64_t new_lang_blob_payload(const new_lang_blob*);
uint64_t new_lang_blob_encoded_size(const new_lang_blob*);
new_lang_blob* new_lang_blob_from_bytes(new_lang_blob_context*,const uint8_t*,uint64_t size,int32_t text);
new_lang_blob* new_lang_blob_decode(new_lang_blob_context*,const uint8_t*,uint64_t size,uint64_t* offset,int32_t text);
int32_t new_lang_blob_encode(const new_lang_blob*,uint8_t*,uint64_t capacity);
/* Borrow count contiguous, possibly unaligned blob pointer slots. Null slots only for count zero. */
new_lang_blob* new_lang_blob_join_list(new_lang_blob_context*,const new_lang_blob*,const uint8_t* slots,uint64_t count);
new_lang_blob* new_lang_blob_join(new_lang_blob_context*,new_lang_blob* const*,uint64_t);
new_lang_blob* new_lang_blob_from_integer(new_lang_blob_context*,const uint8_t*,uint32_t width,int32_t is_signed);
new_lang_blob* new_lang_blob_concat(new_lang_blob_context*,const new_lang_blob*,const new_lang_blob*);
int32_t new_lang_blob_compare(const new_lang_blob*,const new_lang_blob*);
uint32_t new_lang_blob_index(const new_lang_blob*,int64_t index,int32_t text); /* UINT32_MAX = out of bounds */
new_lang_blob* new_lang_blob_slice(new_lang_blob_context*,const new_lang_blob*,uint32_t mask,
                                   int64_t start,int64_t stop,int64_t step,int32_t text);
new_lang_blob* new_lang_blob_from_scalar(new_lang_blob_context*,uint32_t value);
const uint8_t* new_lang_blob_data(const new_lang_blob*); /* loan, never retains */
/* UINT64_MAX denotes absence. Valid offsets are bounded by the blob limit. */
uint64_t new_lang_blob_find(const new_lang_blob*,const new_lang_blob* pattern,uint64_t start);
uint64_t new_lang_blob_find_any(const new_lang_blob*,const new_lang_blob* needles,uint64_t start);
/* First byte outside values, or byte length at/past the end. */
uint64_t new_lang_blob_skip_any(const new_lang_blob*,const new_lang_blob* values,uint64_t start);
new_lang_blob* new_lang_blob_json_quote(new_lang_blob_context*,const new_lang_blob* text);
/* Invalid token: null, status OK, next = 0. Resource failures have non-OK status. */
new_lang_blob* new_lang_blob_json_read(new_lang_blob_context*,const new_lang_blob* data,uint64_t start,uint64_t* next);
uint64_t new_lang_blob_count_byte(const new_lang_blob*,uint32_t byte);
uint64_t new_lang_blob_byte_length(const new_lang_blob*);
/* Full byte offsets. Next returns UINT32_MAX on invalid cursor (end unchanged).
 * Bounds returns start and writes stop. Validated Text only. */
uint32_t new_lang_blob_text_next_wide(const new_lang_blob*,uint64_t offset,uint64_t* end);
uint64_t new_lang_blob_text_bounds_wide(const new_lang_blob*,uint64_t offset,uint32_t trim,uint64_t* end);
/* Legacy packed results. UINT64_MAX on offset overflow or invalid next cursor.
 * Next packs (next offset << 21) | scalar. */
uint64_t new_lang_blob_text_next(const new_lang_blob*,uint64_t offset);
/* Validated Text only. Packed byte bounds (start << 32) | stop. */
uint64_t new_lang_blob_text_bounds(const new_lang_blob*,uint64_t offset,uint32_t trim);
uint64_t new_lang_blob_scalar_length(const new_lang_blob*); /* valid UTF-8 required */
uint64_t new_lang_blob_utf8_error_offset(const new_lang_blob*); /* UINT64_MAX = valid */
int32_t new_lang_blob_is_utf8(const new_lang_blob*);
int32_t new_lang_blob_transfer(new_lang_blob_context*,new_lang_blob* const*,uint64_t,new_lang_blob* const*,uint64_t);
#ifdef __cplusplus
}
#endif
#endif
