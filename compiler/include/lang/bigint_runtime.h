#ifndef NEW_LANG_BIGINT_RUNTIME_H
#define NEW_LANG_BIGINT_RUNTIME_H
#include <stdint.h>
#include "lang/native_abi.h"
#include "lang/payload_runtime.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Internal, sequential runtime ABI. Opaque handles and arrays supplied here
 * are compiler-owned, not source-language pointers. An owned handle counts
 * one logical register payload; the physical immutable object can be shared.
 * Critical errors abort execution; context destruction releases the region.
 */
typedef struct new_lang_big_context new_lang_big_context;
typedef struct new_lang_big new_lang_big;
enum new_lang_big_op {
    NEW_LANG_BIG_ADD, NEW_LANG_BIG_SUB, NEW_LANG_BIG_MUL,
    NEW_LANG_BIG_DIV, NEW_LANG_BIG_MOD, NEW_LANG_BIG_NEG,
    NEW_LANG_BIG_NOT, NEW_LANG_BIG_AND, NEW_LANG_BIG_OR, NEW_LANG_BIG_XOR
};
new_lang_big_context* new_lang_big_context_create(uint32_t bit_limit,uint64_t live_limit);
void new_lang_big_context_destroy(new_lang_big_context*);
int32_t new_lang_big_status(const new_lang_big_context*);
uint64_t new_lang_big_live(const new_lang_big_context*);
uint64_t new_lang_big_peak(const new_lang_big_context*);
/* Borrowed domain for cross-kind List transactions. Context outlives every List. */
const new_lang_payload_domain* new_lang_big_domain(new_lang_big_context*);
uint64_t new_lang_big_payload(const new_lang_big*);
uint64_t new_lang_big_encoded_size(const new_lang_big*);

/* Create one owned reference. Input is exact-width little-endian bits with
 * zero high padding. Signed fixed values are sign interpreted, unsigned
 * values are always nonnegative. The result is canonicalized.
 */
new_lang_big* new_lang_big_from_bits(new_lang_big_context*,uint32_t width,int32_t is_signed,const uint8_t* bytes);
/* Dynamic host entry encoding: uint32 little-endian minimal signed width,
 * followed by ceil(width/8) bytes. Offset advances only on success. */
new_lang_big* new_lang_big_decode(new_lang_big_context*,const uint8_t* bytes,uint64_t size,uint64_t* offset);
int32_t new_lang_big_encode(const new_lang_big*,uint8_t* bytes,uint64_t capacity);
new_lang_big* new_lang_big_unary(new_lang_big_context*,int32_t op,const new_lang_big*);
new_lang_big* new_lang_big_binary(new_lang_big_context*,int32_t op,const new_lang_big*,const new_lang_big*);
new_lang_big* new_lang_big_shift(new_lang_big_context*,int32_t left,const new_lang_big*,uint64_t count);
/* Bounded mathematical successor. The result is within the endpoint
 * interval; temporary arithmetic does not materialize a language Int. */
new_lang_big* new_lang_big_range_advance(new_lang_big_context*,const new_lang_big* current,
    const new_lang_big* stop,const new_lang_big* step,uint32_t step_width,int32_t step_signed,const uint8_t* fixed_step);
int32_t new_lang_big_range_advance_fixed(const new_lang_big* step,uint32_t width,int32_t is_signed,
    const uint8_t* current,const uint8_t* stop,uint8_t* output);
int32_t new_lang_big_compare(const new_lang_big*,const new_lang_big*);
/* Compare to compiler-owned little-endian unsigned magnitude bytes.
 * Canonical magnitude has no trailing zero bytes; zero has size 0.
 * No allocation or logical register charge. */
int32_t new_lang_big_compare_constant(const new_lang_big*,int32_t negative,uint32_t size,const uint8_t* magnitude);
/* Write the exact-width little-endian two's-complement pattern; caller has
 * already proved representability. No allocation or ownership changes. */
void new_lang_big_write_fixed(const new_lang_big*,uint32_t width,uint8_t* bytes);
struct new_lang_blob;
struct new_lang_blob_context;
typedef struct new_lang_blob* (*new_lang_make_text_fn)(struct new_lang_blob_context*,const uint8_t*,uint64_t,int32_t);
struct new_lang_blob* new_lang_big_to_decimal(const new_lang_big*,struct new_lang_blob_context*,
    new_lang_make_text_fn,int32_t* status);
int32_t new_lang_big_negative(const new_lang_big*);
uint64_t new_lang_big_count(const new_lang_big*); /* magnitude, saturates at UINT64_MAX */

/* Simultaneously acquire and release references. Budget is checked for the
 * final live set; actual retains precede releases so aliases and swaps work.
 * A null slot denotes an inactive enum payload leaf and has zero charge;
 * it is never a valid active arbitrary Int value.
 * On failure neither ownership nor accounting changes. */
int32_t new_lang_big_transfer(new_lang_big_context*,new_lang_big* const* acquire,uint64_t acquire_count,
                              new_lang_big* const* release,uint64_t release_count);

#ifdef __cplusplus
}
#endif
#endif
