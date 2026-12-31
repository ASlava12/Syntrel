#ifndef SYNTREL_LIST_RUNTIME_H
#define SYNTREL_LIST_RUNTIME_H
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
typedef struct syntrel_list_leaf {
    uint64_t offset;
    uint32_t kind;
} syntrel_list_leaf;
typedef struct syntrel_list_descriptor {
    uint64_t stride;
    uint64_t logical_slot;
    uint64_t leaf_count;
    const syntrel_list_leaf* leaves;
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
} syntrel_list_descriptor;
typedef struct syntrel_list_context syntrel_list_context;
typedef struct syntrel_list syntrel_list;
typedef struct syntrel_list_builder syntrel_list_builder;

/* The physical slot ceiling is independent of logical payload; all live
 * allocations of this context, not just the result, count against it.
 * Contexts for children must outlive this context. Context destruction is
 * whole-invocation teardown (also on success); all child contexts are destroyed
 * afterwards. During execution use transfer for normal release (including List descendants). Null domains are allowed only for unused payload kinds. */
syntrel_list_context* syntrel_list_context_create(uint64_t element_limit,uint64_t live_limit,
    uint64_t work_limit,const syntrel_payload_domain* bigint,const syntrel_payload_domain* blob);
void syntrel_list_context_destroy(syntrel_list_context*);
int32_t syntrel_list_status(const syntrel_list_context*);
// Zero for allocation failures and saturated charges.
uint32_t syntrel_list_live_error(const syntrel_list_context*,uint64_t* requested,uint64_t* charged,uint64_t* limit);
uint64_t syntrel_list_live(const syntrel_list_context*);
uint64_t syntrel_list_peak(const syntrel_list_context*);
uint64_t syntrel_list_work(const syntrel_list_context*);
/* Read immediately after SYNTREL_LIST_WORK, before any task refund. */
uint32_t syntrel_list_work_error(const syntrel_list_context*,uint64_t* needed,uint64_t* remaining);
// Zero when the failure has no exact logical charge.
uint32_t syntrel_list_blob_live_error(const syntrel_list_context*,uint64_t* requested,uint64_t* charged,uint64_t* limit);
uint64_t syntrel_list_physical(const syntrel_list_context*);
// Native profiler only. Sample before a consuming update. The result
// describes the cause only when the update returns a different header.
uint32_t syntrel_list_detach_mode(const syntrel_list*,uint32_t local);
// Native profiler only. Includes spare slots unless used_only is set.
uint64_t syntrel_list_slot_bytes(const syntrel_list*,uint32_t used_only);
uint64_t syntrel_list_length(const syntrel_list*);
uint64_t syntrel_list_encoded_size(const syntrel_list*);
void syntrel_list_charge(const syntrel_list*,syntrel_payload_charge* out);
/* Valid indices address contiguous stride-byte slots for the duration of a borrow. */
/* An immediately consumed slot projection. Charge the full temporary peak,
 * retaining only the selected leaf (null for a scalar or inactive field). */
int32_t syntrel_list_project(syntrel_list_context*,void* selected,uint32_t kind,void* big,
    void* blob1,void* blob2,syntrel_list* list1,syntrel_list* list2);
const uint8_t* syntrel_list_at(const syntrel_list*,int64_t index); /* null on invalid */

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
typedef struct syntrel_list_value_summary {
    syntrel_payload_charge charge;
    uint64_t max_list, max_bits, max_blob;
} syntrel_list_value_summary;
int32_t syntrel_list_preflight_value(syntrel_list_context*,const syntrel_list_value_summary* summary);
int32_t syntrel_list_preflight(syntrel_list_context*,const syntrel_payload_charge* total);
int32_t syntrel_list_measure_slot(syntrel_list_context*,const syntrel_list_descriptor*,
    const uint8_t* slot,syntrel_payload_charge* accumulated);
syntrel_list_builder* syntrel_list_begin(syntrel_list_context*,const syntrel_list_descriptor*,
    uint64_t count,const syntrel_payload_charge* borrowed_child_charge);
int32_t syntrel_list_put(syntrel_list_context*,syntrel_list_builder*,const uint8_t* slot);
syntrel_list* syntrel_list_finish(syntrel_list_context*,syntrel_list_builder*);
syntrel_list* syntrel_list_create(syntrel_list_context*,const syntrel_list_descriptor*,
    const uint8_t* slots,uint64_t count,int32_t spend_work);
syntrel_list* syntrel_list_repeat(syntrel_list_context*,const syntrel_list_descriptor*,
    const uint8_t* slot,uint64_t count);
syntrel_list* syntrel_shared_create(syntrel_list_context*,const syntrel_list_descriptor*,const uint8_t* slot);
const uint8_t* syntrel_shared_get(const syntrel_list*);
syntrel_list* syntrel_list_concat(syntrel_list_context*,const syntrel_list*,const syntrel_list*);
/* Consumes one exclusive local list on success. Failure leaves it intact. */
syntrel_list* syntrel_list_append_owned(syntrel_list_context*,syntrel_list*,const uint8_t* slot);
// Hints are optional and bounded, even with unlimited execution budgets.
#define SYNTREL_LIST_RESERVE_BYTES (1024u * 1024u)
syntrel_list* syntrel_list_append_reserved(syntrel_list_context*,syntrel_list*,const uint8_t* slot,uint64_t capacity);
syntrel_list* syntrel_list_remove_at(syntrel_list_context*,const syntrel_list*,int64_t index);
syntrel_list* syntrel_list_insert(syntrel_list_context*,const syntrel_list*,int64_t index,const uint8_t* slot);
/* Consumes one owned occurrence, detaching from any remaining owners. */
syntrel_list* syntrel_list_remove_at_cow(syntrel_list_context*,syntrel_list*,int64_t index,uint32_t local);
syntrel_list* syntrel_list_insert_cow(syntrel_list_context*,syntrel_list*,int64_t index,const uint8_t* slot,uint32_t local);
syntrel_list* syntrel_list_append_cow(syntrel_list_context*,syntrel_list*,const uint8_t* slot,uint32_t local);
syntrel_list* syntrel_list_concat_cow(syntrel_list_context*,syntrel_list*,const syntrel_list*,uint32_t local);
syntrel_list* syntrel_list_replace_cow(syntrel_list_context*,syntrel_list*,int64_t index,const uint8_t* slot,uint32_t local);
syntrel_list* syntrel_list_append(syntrel_list_context*,const syntrel_list*,const uint8_t* slot);
syntrel_list* syntrel_list_replace(syntrel_list_context*,const syntrel_list*,int64_t index,const uint8_t* slot);
syntrel_list* syntrel_array_slice(syntrel_list_context*,const syntrel_list_descriptor*,
    const uint8_t* slots,uint64_t count,uint64_t stride,uint32_t mask,int64_t start,int64_t stop,int64_t step);
syntrel_list* syntrel_list_slice(syntrel_list_context*,const syntrel_list*,uint32_t mask,
    int64_t start,int64_t stop,int64_t step);

/* One transaction across all dynamic kinds: no transient double-charge on
 * edges or calls, even when the same object moves between a list and a direct
 * register. Preflight all accounts before pinning or releasing anything. */
/* One-way batches of list handles. Cached charges still cover all three domains. */
int32_t syntrel_list_retain_one(syntrel_list_context*,syntrel_list*);
int32_t syntrel_list_release_one(syntrel_list_context*,syntrel_list*);
int32_t syntrel_list_retain_pair(syntrel_list_context*,syntrel_list*,syntrel_list*);
int32_t syntrel_list_release_pair(syntrel_list_context*,syntrel_list*,syntrel_list*);
int32_t syntrel_list_retain_triple(syntrel_list_context*,syntrel_list*,syntrel_list*,syntrel_list*);
int32_t syntrel_list_release_triple(syntrel_list_context*,syntrel_list*,syntrel_list*,syntrel_list*);
/* Up to one reference per domain in each direction, acquired before release. */
int32_t syntrel_list_exchange(syntrel_list_context*,void* big_in,void* blob_in,syntrel_list* list_in,
    void* big_out,void* blob_out,syntrel_list* list_out);
/* Fixed positions replace tags in small one-way mixed batches. Nulls are inactive. */
int32_t syntrel_list_retain_mixed(syntrel_list_context*,void* big,void* blob1,void* blob2,
    syntrel_list* list1,syntrel_list* list2);
int32_t syntrel_list_release_mixed(syntrel_list_context*,void* big,void* blob1,void* blob2,
    syntrel_list* list1,syntrel_list* list2);
int32_t syntrel_list_transfer(syntrel_list_context*,const syntrel_payload_ref* acquire,uint64_t n,
    const syntrel_payload_ref* release,uint64_t m);
/* Equality uses generated typed comparison, never memcmp of slot bytes.
 * Charge its operands (including nested descendants) once at the root. */
int32_t syntrel_list_compare_work(syntrel_list_context*,const syntrel_payload_ref* operands,uint64_t count);

/* Canonical boundary schema (separate from target-native slot descriptor).
 * For product/variant/sum, extent is number of children; for Array it is
 * element count. Array/List each have exactly one child. List and indirect
 * Array carry the logical charge of one slot. Inline Array has zero
 * logical_slot. Only List has a length prefix in the wire. All descriptors
 * are compiler-owned immutable metadata, not part of external wire. */
enum syntrel_wire_kind {
    SYNTREL_WIRE_UNIT, SYNTREL_WIRE_FIXED, SYNTREL_WIRE_CHAR,
    SYNTREL_WIRE_BIG, SYNTREL_WIRE_TEXT, SYNTREL_WIRE_BYTES,
    SYNTREL_WIRE_PRODUCT, SYNTREL_WIRE_ARRAY, SYNTREL_WIRE_SUM,
    SYNTREL_WIRE_VARIANT, SYNTREL_WIRE_LIST
};
typedef struct syntrel_wire_type {
    uint32_t kind, bits;
    uint64_t extent, logical_slot;
    const struct syntrel_wire_type* const* children;
} syntrel_wire_type;
/* Validate one List or indirect Array before decoding any child handles.
 * Deep schemas may use temporary traversal storage. No value is allocated.
 * Offset only advances on success. The context status
 * matches the return code, including malformed inputs. Refinement/nominal
 * invariants are still checked by the generated typed decoder. */
int32_t syntrel_list_prescan(syntrel_list_context*,const syntrel_wire_type*,
    const uint8_t* bytes,uint64_t size,uint64_t* offset);

#ifdef __cplusplus
}
#endif
#endif
