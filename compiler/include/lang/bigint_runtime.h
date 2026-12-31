#ifndef SYNTREL_BIGINT_RUNTIME_H
#define SYNTREL_BIGINT_RUNTIME_H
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
typedef struct syntrel_big_context syntrel_big_context;
typedef struct syntrel_big syntrel_big;
enum syntrel_big_op {
    SYNTREL_BIG_ADD, SYNTREL_BIG_SUB, SYNTREL_BIG_MUL,
    SYNTREL_BIG_DIV, SYNTREL_BIG_MOD, SYNTREL_BIG_NEG,
    SYNTREL_BIG_NOT, SYNTREL_BIG_AND, SYNTREL_BIG_OR, SYNTREL_BIG_XOR,
    SYNTREL_BIG_DIV_PAIR, SYNTREL_BIG_MOD_PAIR
};
syntrel_big_context* syntrel_big_context_create(uint32_t bit_limit,uint64_t live_limit);
uint32_t syntrel_big_context_bits(const syntrel_big_context*);
void syntrel_big_context_destroy(syntrel_big_context*);
int32_t syntrel_big_status(const syntrel_big_context*);
// Zero for allocation failures and saturated charges.
uint32_t syntrel_big_live_error(const syntrel_big_context*,uint64_t* requested,uint64_t* charged,uint64_t* limit);
uint64_t syntrel_big_live(const syntrel_big_context*);
uint64_t syntrel_big_peak(const syntrel_big_context*);
/* Borrowed domain for cross-kind List transactions. Context outlives every List. */
const syntrel_payload_domain* syntrel_big_domain(syntrel_big_context*);
uint64_t syntrel_big_payload(const syntrel_big*);
uint64_t syntrel_big_encoded_size(const syntrel_big*);

/* Create one owned reference. Input is exact-width little-endian bits with
 * zero high padding. Signed fixed values are sign interpreted, unsigned
 * values are always nonnegative. The result is canonicalized.
 */
syntrel_big* syntrel_big_from_bits(syntrel_big_context*,uint32_t width,int32_t is_signed,const uint8_t* bytes);
/* Dynamic host entry encoding: uint32 little-endian minimal signed width,
 * followed by ceil(width/8) bytes. Offset advances only on success. */
syntrel_big* syntrel_big_decode(syntrel_big_context*,const uint8_t* bytes,uint64_t size,uint64_t* offset);
int32_t syntrel_big_encode(const syntrel_big*,uint8_t* bytes,uint64_t capacity);
syntrel_big* syntrel_big_unary(syntrel_big_context*,int32_t op,const syntrel_big*);
/* Compiler-verified magnitude in least-significant word first order.
 * The sign includes subtraction. The caller checks the source literal width. */
syntrel_big* syntrel_big_add_constant(syntrel_big_context*,const syntrel_big*,int32_t negative,
                                      uint32_t count,const uint32_t* words);
/* MUL, DIV or MOD with compiler-verified least-significant word first
 * magnitude and original signed width. The caller checks the width limit. */
syntrel_big* syntrel_big_product_or_division_constant(syntrel_big_context*,int32_t op,const syntrel_big*,
    int32_t negative,uint32_t bits,uint32_t count,const uint32_t* words);
/* A successful *_PAIR returns the first value in source order. Finish at
 * the adjacent second instruction, after its releases and step check. */
syntrel_big* syntrel_big_division_finish(syntrel_big_context*);
syntrel_big* syntrel_big_binary(syntrel_big_context*,int32_t op,const syntrel_big*,const syntrel_big*);
syntrel_big* syntrel_big_shift(syntrel_big_context*,int32_t left,const syntrel_big*,uint64_t count);
/* Bounded mathematical successor. The result is within the endpoint
 * interval; temporary arithmetic does not materialize a language Int. */
syntrel_big* syntrel_big_range_advance(syntrel_big_context*,const syntrel_big* current,
    const syntrel_big* stop,const syntrel_big* step,uint32_t step_width,int32_t step_signed,const uint8_t* fixed_step);
int32_t syntrel_big_range_advance_fixed(const syntrel_big* step,uint32_t width,int32_t is_signed,
    const uint8_t* current,const uint8_t* stop,uint8_t* output);
syntrel_big* syntrel_big_range_advance_by(syntrel_big_context*,const syntrel_big* current,
    const syntrel_big* stop,const syntrel_big* step,uint32_t step_width,int32_t step_signed,const uint8_t* fixed_step,uint64_t count);
int32_t syntrel_big_range_advance_fixed_by(const syntrel_big* step,uint32_t width,int32_t is_signed,
    const uint8_t* current,const uint8_t* stop,uint8_t* output,uint64_t count);
int32_t syntrel_big_compare(const syntrel_big*,const syntrel_big*);
/* Compare to compiler-owned little-endian unsigned magnitude bytes.
 * Canonical magnitude has no trailing zero bytes; zero has size 0.
 * No allocation or logical register charge. */
int32_t syntrel_big_compare_constant(const syntrel_big*,int32_t negative,uint32_t size,const uint8_t* magnitude);
/* Write the exact-width little-endian two's-complement pattern; caller has
 * already proved representability. No allocation or ownership changes. */
void syntrel_big_write_fixed(const syntrel_big*,uint32_t width,uint8_t* bytes);
struct syntrel_blob;
struct syntrel_blob_context;
typedef struct syntrel_blob* (*syntrel_make_text_fn)(struct syntrel_blob_context*,const uint8_t*,uint64_t,int32_t);
struct syntrel_blob* syntrel_big_to_decimal(const syntrel_big*,struct syntrel_blob_context*,
    syntrel_make_text_fn,int32_t* status);
int32_t syntrel_big_negative(const syntrel_big*);
uint64_t syntrel_big_count(const syntrel_big*); /* magnitude, saturates at UINT64_MAX */

/* Simultaneously acquire and release references. Budget is checked for the
 * final live set; actual retains precede releases so aliases and swaps work.
 * A null slot denotes an inactive enum payload leaf and has zero charge;
 * it is never a valid active arbitrary Int value.
 * On failure neither ownership nor accounting changes. */
int32_t syntrel_big_transfer(syntrel_big_context*,syntrel_big* const* acquire,uint64_t acquire_count,
                              syntrel_big* const* release,uint64_t release_count);

#ifdef __cplusplus
}
#endif
#endif
