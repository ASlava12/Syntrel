#ifndef NEW_LANG_LIST_RUNTIME_H
#define NEW_LANG_LIST_RUNTIME_H
#include "lang/native_abi.h"
#include "lang/payload_runtime.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Target-native slot layout. A generated descriptor is immutable and outlives
 * its lists. Stride is target alloc size (minimum 1); slots are byte-addressed
 * and compiler loads/stores must use align 1. The descriptor lists every
 * dynamic pointer field, including null inactive enum leaves, but does not
 * expand nested List handles. Slot charge is target-independent. */
typedef struct new_lang_list_leaf {
    uint64_t offset;
    uint32_t kind;
} new_lang_list_leaf;
typedef struct new_lang_list_descriptor {
    uint64_t stride;
    uint64_t logical_slot;
    uint64_t leaf_count;
    const new_lang_list_leaf* leaves;
    /* Infallible generated typed callback. Reads active payload only and
     * returns canonical element wire size (saturating at UINT64_MAX).
     * Child List sizes are cached; never expands a nested shared graph. */
    uint64_t (*encoded_size)(const uint8_t* slot);
    /* Reserved for ABI compatibility. Old descriptors may supply the
     * historical inline depth. Iterative release ignores it. */
#ifdef __cplusplus
    uint64_t inline_depth{};
#else
    uint64_t inline_depth;
#endif
} new_lang_list_descriptor;
typedef struct new_lang_list_context new_lang_list_context;
typedef struct new_lang_list new_lang_list;
typedef struct new_lang_list_builder new_lang_list_builder;

/* The physical slot ceiling is independent of logical payload; all live
 * allocations of this context, not just the result, count against it.
 * Contexts for children must outlive this context. Context destruction is
 * whole-invocation teardown (also on success); all child contexts are destroyed
 * afterwards. During execution use transfer for normal release (including List descendants). Null domains are allowed only for unused payload kinds. */
new_lang_list_context* new_lang_list_context_create(uint64_t element_limit,uint64_t live_limit,
    uint64_t work_limit,const new_lang_payload_domain* bigint,const new_lang_payload_domain* blob);
void new_lang_list_context_destroy(new_lang_list_context*);
int32_t new_lang_list_status(const new_lang_list_context*);
uint64_t new_lang_list_live(const new_lang_list_context*);
uint64_t new_lang_list_peak(const new_lang_list_context*);
uint64_t new_lang_list_work(const new_lang_list_context*);
uint64_t new_lang_list_physical(const new_lang_list_context*);
uint64_t new_lang_list_length(const new_lang_list*);
uint64_t new_lang_list_encoded_size(const new_lang_list*);
void new_lang_list_charge(const new_lang_list*,new_lang_payload_charge* out);
/* Valid indices address contiguous stride-byte slots for the duration of a borrow. */
const uint8_t* new_lang_list_at(const new_lang_list*,int64_t index); /* null on invalid */

/* Build an owned result from borrowed slots. Materialization can skip work
 * charging for wire/literal loading. Failures publish no allocation, retain
 * no child, and make no change to live charges. */
/* Generated constructors need no variable-size stack temporary. The
 * borrowed path first accumulates the charges of each typed source slot
 * (one reusable fixed slot is sufficient), then begins with that summary.
 * The owned path (null summary) adopts already-accounted child references
 * from wire decoding or a MIR constant, without retaining or double charging.
 * Fill in order and finish; a builder is not a source-language value.
 * On any failure the entire invocation is torn down, including builders. */
/* Validate known recursive payload before materialization (constant or a
 * validated wire prescan). No allocations or account changes. */
typedef struct new_lang_list_value_summary {
    new_lang_payload_charge charge;
    uint64_t max_list, max_bits, max_blob;
} new_lang_list_value_summary;
int32_t new_lang_list_preflight_value(new_lang_list_context*,const new_lang_list_value_summary* summary);
int32_t new_lang_list_preflight(new_lang_list_context*,const new_lang_payload_charge* total);
int32_t new_lang_list_measure_slot(new_lang_list_context*,const new_lang_list_descriptor*,
    const uint8_t* slot,new_lang_payload_charge* accumulated);
new_lang_list_builder* new_lang_list_begin(new_lang_list_context*,const new_lang_list_descriptor*,
    uint64_t count,const new_lang_payload_charge* borrowed_child_charge);
int32_t new_lang_list_put(new_lang_list_context*,new_lang_list_builder*,const uint8_t* slot);
new_lang_list* new_lang_list_finish(new_lang_list_context*,new_lang_list_builder*);
new_lang_list* new_lang_list_create(new_lang_list_context*,const new_lang_list_descriptor*,
    const uint8_t* slots,uint64_t count,int32_t spend_work);
new_lang_list* new_lang_list_repeat(new_lang_list_context*,const new_lang_list_descriptor*,
    const uint8_t* slot,uint64_t count);
new_lang_list* new_lang_shared_create(new_lang_list_context*,const new_lang_list_descriptor*,const uint8_t* slot);
const uint8_t* new_lang_shared_get(const new_lang_list*);
new_lang_list* new_lang_list_concat(new_lang_list_context*,const new_lang_list*,const new_lang_list*);
/* Consumes one exclusive local list on success. Failure leaves it intact. */
new_lang_list* new_lang_list_append_owned(new_lang_list_context*,new_lang_list*,const uint8_t* slot);
/* Consumes one owned occurrence, detaching from any remaining owners. */
new_lang_list* new_lang_list_append_cow(new_lang_list_context*,new_lang_list*,const uint8_t* slot,uint32_t local);
new_lang_list* new_lang_list_concat_cow(new_lang_list_context*,new_lang_list*,const new_lang_list*,uint32_t local);
new_lang_list* new_lang_list_replace_cow(new_lang_list_context*,new_lang_list*,int64_t index,const uint8_t* slot,uint32_t local);
new_lang_list* new_lang_list_append(new_lang_list_context*,const new_lang_list*,const uint8_t* slot);
new_lang_list* new_lang_list_replace(new_lang_list_context*,const new_lang_list*,int64_t index,const uint8_t* slot);
new_lang_list* new_lang_array_slice(new_lang_list_context*,const new_lang_list_descriptor*,
    const uint8_t* slots,uint64_t count,uint64_t stride,uint32_t mask,int64_t start,int64_t stop,int64_t step);
new_lang_list* new_lang_list_slice(new_lang_list_context*,const new_lang_list*,uint32_t mask,
    int64_t start,int64_t stop,int64_t step);

/* One transaction across all dynamic kinds: no transient double-charge on
 * edges or calls, even when the same object moves between a list and a direct
 * register. Preflight all accounts before pinning or releasing anything. */
int32_t new_lang_list_transfer(new_lang_list_context*,const new_lang_payload_ref* acquire,uint64_t n,
    const new_lang_payload_ref* release,uint64_t m);
/* Equality uses generated typed comparison, never memcmp of slot bytes.
 * Charge its operands (including nested descendants) once at the root. */
int32_t new_lang_list_compare_work(new_lang_list_context*,const new_lang_payload_ref* operands,uint64_t count);

/* Canonical boundary schema (separate from target-native slot descriptor).
 * For product/variant/sum, extent is number of children; for Array it is
 * element count. Array/List each have exactly one child. List and indirect
 * Array carry the logical charge of one slot. Inline Array has zero
 * logical_slot. Only List has a length prefix in the wire. All descriptors
 * are compiler-owned immutable metadata, not part of external wire. */
enum new_lang_wire_kind {
    NEW_LANG_WIRE_UNIT, NEW_LANG_WIRE_FIXED, NEW_LANG_WIRE_CHAR,
    NEW_LANG_WIRE_BIG, NEW_LANG_WIRE_TEXT, NEW_LANG_WIRE_BYTES,
    NEW_LANG_WIRE_PRODUCT, NEW_LANG_WIRE_ARRAY, NEW_LANG_WIRE_SUM,
    NEW_LANG_WIRE_VARIANT, NEW_LANG_WIRE_LIST
};
typedef struct new_lang_wire_type {
    uint32_t kind, bits;
    uint64_t extent, logical_slot;
    const struct new_lang_wire_type* const* children;
} new_lang_wire_type;
/* Validate one List or indirect Array before decoding any child handles.
 * Deep schemas may use temporary traversal storage. No value is allocated.
 * Offset only advances on success. The context status
 * matches the return code, including malformed inputs. Refinement/nominal
 * invariants are still checked by the generated typed decoder. */
int32_t new_lang_list_prescan(new_lang_list_context*,const new_lang_wire_type*,
    const uint8_t* bytes,uint64_t size,uint64_t* offset);

#ifdef __cplusplus
}
#endif
#endif
