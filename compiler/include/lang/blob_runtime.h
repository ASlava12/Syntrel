#ifndef SYNTREL_BLOB_RUNTIME_H
#define SYNTREL_BLOB_RUNTIME_H
#include <stdint.h>
#include "lang/native_abi.h"
#include "lang/payload_runtime.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Compiler-owned immutable storage handles. Logical charge is max(1,size)
 * per owned reference; physical bytes are shared until the last release. */
typedef struct syntrel_blob_context syntrel_blob_context;
typedef struct syntrel_blob syntrel_blob;
/* Internal ABI for native code. A live blob starts with this immutable pair.
 * The versioned constructor prevents linking direct reads to older runtimes. */
typedef struct syntrel_blob_prefix {
    const char* bytes;
    uint64_t length;
} syntrel_blob_prefix;
syntrel_blob_context* syntrel_blob_context_create_v2(uint64_t value_limit,uint64_t live_limit);
syntrel_blob_context* syntrel_blob_context_create(uint64_t value_limit,uint64_t live_limit);
void syntrel_blob_context_destroy(syntrel_blob_context*);
int32_t syntrel_blob_status(const syntrel_blob_context*);
// Read immediately after SYNTREL_BLOB_BYTES. A nonzero minimum denotes a prefix.
void syntrel_blob_byte_error(const syntrel_blob_context*,uint64_t* needed,uint64_t* minimum,uint64_t* limit);
// Zero when the failure has no exact logical charge.
uint32_t syntrel_blob_live_error(const syntrel_blob_context*,uint64_t* requested,uint64_t* charged,uint64_t* limit);
uint64_t syntrel_blob_live(const syntrel_blob_context*);
uint64_t syntrel_blob_peak(const syntrel_blob_context*);
/* Borrowed domain for cross-kind List transactions. Context outlives every List. */
const syntrel_payload_domain* syntrel_blob_domain(syntrel_blob_context*);
uint64_t syntrel_blob_payload(const syntrel_blob*);
uint64_t syntrel_blob_encoded_size(const syntrel_blob*);
syntrel_blob* syntrel_blob_from_bytes(syntrel_blob_context*,const uint8_t*,uint64_t size,int32_t text);
syntrel_blob* syntrel_blob_decode(syntrel_blob_context*,const uint8_t*,uint64_t size,uint64_t* offset,int32_t text);
int32_t syntrel_blob_encode(const syntrel_blob*,uint8_t*,uint64_t capacity);
/* Borrow count contiguous, possibly unaligned blob pointer slots. Null slots only for count zero. */
syntrel_blob* syntrel_blob_join_list(syntrel_blob_context*,const syntrel_blob*,const uint8_t* slots,uint64_t count);
syntrel_blob* syntrel_blob_join(syntrel_blob_context*,syntrel_blob* const*,uint64_t);
syntrel_blob* syntrel_blob_from_integer(syntrel_blob_context*,const uint8_t*,uint32_t width,int32_t is_signed);
syntrel_blob* syntrel_blob_concat(syntrel_blob_context*,const syntrel_blob*,const syntrel_blob*);
#define SYNTREL_BLOB_RESERVE_BYTES (1024u * 1024u)
/* Preserve both inputs. A nonzero prepend selects the right accumulator. */
syntrel_blob* syntrel_blob_concat_reserved(syntrel_blob_context*,const syntrel_blob*,const syntrel_blob*,
                                         uint64_t seed,uint64_t capacity,uint32_t prepend);
int32_t syntrel_blob_compare(const syntrel_blob*,const syntrel_blob*);
uint32_t syntrel_blob_index(const syntrel_blob*,int64_t index,int32_t text); /* UINT32_MAX = out of bounds */
syntrel_blob* syntrel_blob_slice(syntrel_blob_context*,syntrel_blob*,uint32_t mask,
                                   int64_t start,int64_t stop,int64_t step,int32_t text);
syntrel_blob* syntrel_blob_from_scalar(syntrel_blob_context*,uint32_t value);
/* Native profile queries on live values. Capacity includes inline storage. */
uint64_t syntrel_blob_capacity(const syntrel_blob*);
uint32_t syntrel_blob_shares_storage(const syntrel_blob*,const syntrel_blob*);
const uint8_t* syntrel_blob_data(const syntrel_blob*); /* loan, never retains */
/* UINT64_MAX denotes absence. Valid offsets are bounded by the blob limit. */
uint64_t syntrel_blob_find(const syntrel_blob*,const syntrel_blob* pattern,uint64_t start);
uint64_t syntrel_blob_find_text_offset(const syntrel_blob*,const syntrel_blob* pattern,uint64_t bound,int32_t reverse);
uint64_t syntrel_blob_rfind(const syntrel_blob*,const syntrel_blob* pattern,uint64_t stop);
uint64_t syntrel_blob_find_any_range(const syntrel_blob*,const syntrel_blob*,uint64_t start,uint64_t stop);
uint64_t syntrel_blob_find_any(const syntrel_blob*,const syntrel_blob* needles,uint64_t start);
/* First byte outside values, or byte length at/past the end. */
uint64_t syntrel_blob_skip_any_range(const syntrel_blob*,const syntrel_blob*,uint64_t start,uint64_t stop);
uint64_t syntrel_blob_skip_any(const syntrel_blob*,const syntrel_blob* values,uint64_t start);
int32_t syntrel_blob_parse_int(const syntrel_blob*,uint32_t width,uint32_t is_signed,uint8_t* out);
int32_t syntrel_blob_matches_edge(const syntrel_blob*,const syntrel_blob*,int32_t suffix);
/* Null output on a miss or failure. A match always returns one owned reference. */
int32_t syntrel_blob_strip(syntrel_blob_context*,syntrel_blob*,const syntrel_blob*,int32_t suffix,syntrel_blob**);
/* Two owned outputs on a match, two nulls on absence or failure. */
int32_t syntrel_blob_split_once(syntrel_blob_context*,const syntrel_blob*,const syntrel_blob*,
                                int32_t last,syntrel_blob** left,syntrel_blob** right);
int32_t syntrel_blob_text_slice(syntrel_blob_context*,syntrel_blob*,uint64_t,uint64_t,syntrel_blob**);
syntrel_blob* syntrel_blob_trim(syntrel_blob_context*,syntrel_blob*);
syntrel_blob* syntrel_blob_ascii_lower(syntrel_blob_context*,syntrel_blob*);
/* Borrowed constant patterns. The length excludes any trailing terminator. */
uint64_t syntrel_blob_find_range(const syntrel_blob*,const syntrel_blob*,uint64_t start,uint64_t stop,int32_t reverse);
uint64_t syntrel_blob_find_byte_range(const syntrel_blob*,uint32_t byte,uint64_t start,uint64_t stop,int32_t reverse);
uint64_t syntrel_blob_find_range_literal(const syntrel_blob*,const uint8_t*,uint64_t,uint64_t start,uint64_t stop,int32_t reverse);
uint64_t syntrel_blob_find_literal(const syntrel_blob*,const uint8_t*,uint64_t,uint64_t bound,int32_t reverse,int32_t text);
int32_t syntrel_blob_matches_literal(const syntrel_blob*,const uint8_t*,uint64_t,int32_t suffix);
int32_t syntrel_blob_strip_literal(syntrel_blob_context*,syntrel_blob*,const uint8_t*,uint64_t,int32_t suffix,syntrel_blob**);
int32_t syntrel_blob_split_literal(syntrel_blob_context*,const syntrel_blob*,const uint8_t*,uint64_t,int32_t last,syntrel_blob**,syntrel_blob**);
int32_t syntrel_blob_eq_ascii_range(const syntrel_blob*,const syntrel_blob*,uint64_t,uint64_t);
int32_t syntrel_blob_eq_ascii_range_literal(const syntrel_blob*,const uint8_t*,uint64_t,uint64_t,uint64_t);
int32_t syntrel_blob_eq_literal(const syntrel_blob*,const uint8_t*,uint64_t);
int32_t syntrel_blob_eq_ascii_literal(const syntrel_blob*,const uint8_t*,uint64_t);
int32_t syntrel_blob_eq_ignore_ascii_case(const syntrel_blob*,const syntrel_blob*);
syntrel_blob* syntrel_blob_json_quote(syntrel_blob_context*,const syntrel_blob* text);
/* Invalid token: null, status OK, next = 0. Resource failures have non-OK status. */
syntrel_blob* syntrel_blob_json_read(syntrel_blob_context*,const syntrel_blob* data,uint64_t start,uint64_t* next);
uint64_t syntrel_blob_count_byte(const syntrel_blob*,uint32_t byte);
uint64_t syntrel_blob_byte_length(const syntrel_blob*);
/* Full byte offsets. Next returns UINT32_MAX on invalid cursor (end unchanged).
 * Bounds returns start and writes stop. Validated Text only. */
uint32_t syntrel_blob_text_next_wide(const syntrel_blob*,uint64_t offset,uint64_t* end);
uint64_t syntrel_blob_previous_field(const syntrel_blob*,uint64_t end,uint64_t* stop);
uint64_t syntrel_blob_text_bounds_wide(const syntrel_blob*,uint64_t offset,uint32_t trim,uint64_t* end);
/* Legacy packed results. UINT64_MAX on offset overflow or invalid next cursor.
 * Next packs (next offset << 21) | scalar. */
uint64_t syntrel_blob_text_next(const syntrel_blob*,uint64_t offset);
/* Validated Text only. Packed byte bounds (start << 32) | stop. */
uint64_t syntrel_blob_text_bounds(const syntrel_blob*,uint64_t offset,uint32_t trim);
uint64_t syntrel_blob_scalar_length(const syntrel_blob*); /* valid UTF-8 required */
uint64_t syntrel_blob_utf8_error_offset(const syntrel_blob*); /* UINT64_MAX = valid */
/* Invalid UTF-8 sets a range-relative offset and returns NULL without allocating.
   With UINT64_MAX, a NULL result signals a runtime failure. */
syntrel_blob* syntrel_blob_decode_range(syntrel_blob_context*,syntrel_blob*,uint64_t start,uint64_t size,uint64_t* error);
int32_t syntrel_blob_is_utf8(const syntrel_blob*);
/* Single-domain batches passed directly by generated code. Null slots are inert. */
int32_t syntrel_blob_retain_one(syntrel_blob_context*,syntrel_blob*);
int32_t syntrel_blob_release_one(syntrel_blob_context*,syntrel_blob*);
int32_t syntrel_blob_retain_pair(syntrel_blob_context*,syntrel_blob*,syntrel_blob*);
int32_t syntrel_blob_release_pair(syntrel_blob_context*,syntrel_blob*,syntrel_blob*);
/* Null slots are unused. The optional release funds the same transaction. */
int32_t syntrel_blob_acquire_four(syntrel_blob_context*,syntrel_blob*,syntrel_blob*,syntrel_blob*,syntrel_blob*,syntrel_blob* release);
int32_t syntrel_blob_release_four(syntrel_blob_context*,syntrel_blob*,syntrel_blob*,syntrel_blob*,syntrel_blob*);
int32_t syntrel_blob_transfer(syntrel_blob_context*,syntrel_blob* const*,uint64_t,syntrel_blob* const*,uint64_t);
#ifdef __cplusplus
}
#endif
#endif
