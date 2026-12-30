#ifndef SYNTREL_NATIVE_ABI_H
#define SYNTREL_NATIVE_ABI_H
#define SYNTREL_NATIVE_ABI_VERSION 1
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Prototype C ABI, not a stable user-language ABI. The compiler supplies
 * entry-specific packed argument/output lengths. Scalars use little-endian
 * bit patterns, ceil(bits/8) bytes; Unit is one zero byte. High padding bits
 * must be zero even for signed integers. Char uses 21 bits (3 bytes),
 * restricted to Unicode scalar values (surrogates and > U+10FFFF invalid).
 * On failure output is unchanged.
 * Products use recursively concatenated field encodings: tuple position,
 * nominal declaration order, canonical record name order, or Array index order (no padding
 * or extra header). Empty nominal products and zero-length Arrays use one zero byte.
 * Sum values use a uint32 little-endian tag (declaration ordinal), then
 * only the active payload fields in declaration order. A nullary variant
 * has no payload bytes. For any result whose type contains a sum, even
 * when no Int runtime is needed, output_size is capacity and the unused
 * suffix remains unchanged. Sum input must consume the exact buffer.
 *
 * Caller supplies valid buffers of the respective lengths (args may be NULL
 * for zero bytes), and a writable, distinct uint32_t error_site. Invalid
 * pointers are outside the external C contract, not safe-language values.
 * error_site is zero on success or a wrapper-level error, otherwise an index
 * into the artifact's source-site table (one based).
 */
enum syntrel_status {
    SYNTREL_OK = 0,
    SYNTREL_OVERFLOW = 1,
    SYNTREL_STEP_LIMIT = 2,
    SYNTREL_DEPTH_LIMIT = 3,
    SYNTREL_BAD_ARGUMENT = 4,
    SYNTREL_DIVIDE_ZERO = 5,
    SYNTREL_NEGATIVE_SHIFT = 6,
    SYNTREL_BIGINT_BITS = 7,
    SYNTREL_BIGINT_MEMORY = 8,
    SYNTREL_OUTPUT_SIZE = 9,
    SYNTREL_INTERNAL = 10,
    SYNTREL_BIGINT_CONFIGURATION = 11,
    SYNTREL_VARIANT = 12,
    SYNTREL_MATCH_FAILURE = 13,
    SYNTREL_PRECONDITION = 14,
    SYNTREL_POSTCONDITION = 15,
    SYNTREL_ASSERTION = 16,
    SYNTREL_CONSTRAINT = 17,
    SYNTREL_INVARIANT = 18,
    SYNTREL_BLOB_BYTES = 19,
    SYNTREL_BLOB_MEMORY = 20,
    SYNTREL_BLOB_CONFIGURATION = 21,
    SYNTREL_INDEX = 22,
    SYNTREL_SLICE_STEP = 23,
    SYNTREL_SLICE_BOUNDS = 24,
    SYNTREL_LIST_ELEMENTS = 25,
    SYNTREL_LIST_MEMORY = 26,
    SYNTREL_LIST_WORK = 27,
    SYNTREL_LIST_CONFIGURATION = 28,
    SYNTREL_LIST_PHYSICAL = 29,
    SYNTREL_TEXT_CURSOR = 30,
    SYNTREL_RANGE_STEP = 31,
    SYNTREL_HEAP_DEPTH = 32,
    SYNTREL_CONSOLE_LIMIT = 33,
    SYNTREL_CONSOLE_PROTOCOL = 34,
    SYNTREL_DECIMAL_LIMIT = 35,
    SYNTREL_FILE_IO_LIMIT = 36,
    SYNTREL_PROCESS_ATTEMPT_LIMIT = 37,
    SYNTREL_TASK_LIMIT = 38,
    SYNTREL_CHUNK_SIZE = 39,
    SYNTREL_STACK_LIMIT = 40
};
typedef int32_t (*syntrel_entry_fn)(
    const uint8_t* args, uint64_t args_size,
    uint8_t* output, uint64_t output_size,
    uint64_t steps, uint64_t call_depth, uint32_t* error_site);

int32_t syntrel_entry(
    const uint8_t* args, uint64_t args_size,
    uint8_t* output, uint64_t output_size,
    uint64_t steps, uint64_t call_depth, uint32_t* error_site);

/* Freestanding RV64 --stack-guard. stack_bottom is the lowest writable
 * address of the current stack. An entry rejection leaves error_site untouched. */
int32_t syntrel_entry_stack(
    const uint8_t* args, uint64_t args_size,
    uint8_t* output, uint64_t output_size,
    uint64_t steps, uint64_t call_depth, uint32_t* error_site, uintptr_t stack_bottom);

/* Used only when the reachable code needs the arbitrary Int runtime.
 * BigInt arguments/results use uint32 little-endian signed bit width +
 * ceil(width/8) payload bytes, minimal two's-complement, zero padding.
 * output_size is capacity for Int, products containing Int, or sums; only the encoded prefix is
 * written on success. Optional peak_bytes receives charged live payload
 * when a context was created; if non-null it is valid writable storage
 * distinct from args, output, and error_site. Fixed arguments/results
 * retain the scalar layout; fixed output size is exact.
 */
typedef int32_t (*syntrel_entry_big_fn)(
    const uint8_t* args, uint64_t args_size, uint8_t* output, uint64_t output_size,
    uint64_t steps, uint64_t call_depth, uint32_t bigint_bits, uint64_t live_bytes,
    uint64_t* peak_bytes, uint32_t* error_site);
int32_t syntrel_entry_big(
    const uint8_t* args, uint64_t args_size, uint8_t* output, uint64_t output_size,
    uint64_t steps, uint64_t call_depth, uint32_t bigint_bits, uint64_t live_bytes,
    uint64_t* peak_bytes, uint32_t* error_site);

/* Used when Text/Bytes is reachable. Blob leaves use a uint64 little-endian
 * byte length followed by exactly that many bytes; Text additionally must
 * be valid UTF-8. The previous scalar/BigInt encodings are unchanged.
 * Only the necessary runtime components are linked. Blob per-value and
 * live-payload limits are separate from the corresponding Int limits.
 * Optional peak counters receive values if their respective contexts were
 * created; each non-null counter must be writable and distinct from all
 * other buffers. Result capacity and failure atomicity follow entry_big.
 */
typedef int32_t (*syntrel_entry_values_fn)(
    const uint8_t* args,uint64_t args_size,uint8_t* output,uint64_t output_size,
    uint64_t steps,uint64_t call_depth,uint32_t bigint_bits,uint64_t bigint_live_bytes,
    uint64_t blob_bytes,uint64_t blob_live_bytes,uint64_t* peak_bigint_bytes,
    uint64_t* peak_blob_bytes,uint32_t* error_site);
int32_t syntrel_entry_values(
    const uint8_t* args,uint64_t args_size,uint8_t* output,uint64_t output_size,
    uint64_t steps,uint64_t call_depth,uint32_t bigint_bits,uint64_t bigint_live_bytes,
    uint64_t blob_bytes,uint64_t blob_live_bytes,uint64_t* peak_bigint_bytes,
    uint64_t* peak_blob_bytes,uint32_t* error_site);

/* List wire: uint64 little-endian count, then canonical element encodings
 * in index order (no internal target layout, pointers, capacity, or padding).
 * All result sizes containing List are capacities. Separate list limits and
 * metrics are appended in this new entry variant; existing symbols unchanged.
 */
typedef int32_t (*syntrel_entry_lists_fn)(
    const uint8_t* args,uint64_t args_size,uint8_t* output,uint64_t output_size,
    uint64_t steps,uint64_t call_depth,uint32_t bigint_bits,uint64_t bigint_live_bytes,
    uint64_t blob_bytes,uint64_t blob_live_bytes,uint64_t list_elements,uint64_t list_live_bytes,
    uint64_t list_work_bytes,uint64_t* peak_bigint_bytes,uint64_t* peak_blob_bytes,
    uint64_t* peak_list_bytes,uint64_t* charged_list_work,uint32_t* error_site);
int32_t syntrel_entry_lists(
    const uint8_t* args,uint64_t args_size,uint8_t* output,uint64_t output_size,
    uint64_t steps,uint64_t call_depth,uint32_t bigint_bits,uint64_t bigint_live_bytes,
    uint64_t blob_bytes,uint64_t blob_live_bytes,uint64_t list_elements,uint64_t list_live_bytes,
    uint64_t list_work_bytes,uint64_t* peak_bigint_bytes,uint64_t* peak_blob_bytes,
    uint64_t* peak_list_bytes,uint64_t* charged_list_work,uint32_t* error_site);


/* Invocation-local, synchronous console capability. Both streams carry arbitrary
 * bytes, including NUL, under one budget. Data is borrowed for
 * the call only. Return 0 with the full byte count on success or 1 with a
 * prefix count on failure; no retention, reentry, or exceptions. A missing
 * sink/callback is a typed Unavailable for a nonempty operation. Empty
 * write succeeds even without a sink. The sink may accept bytes even if
 * the enclosing language invocation later fails critically. */
typedef struct syntrel_console_sink {
    void* user;
    int32_t (*write)(void* user,uint32_t stream,const uint8_t* data,uint64_t size,uint64_t* written);
} syntrel_console_sink;
enum { SYNTREL_CONSOLE_STDOUT = 0, SYNTREL_CONSOLE_STDERR = 1 };
/* Only reachable console operations select this ABI. io_bytes bounds
 * cumulative requested bytes of operations with a sink (reserve the whole
 * write_line before either chunk, no refund on failure); optional io_written
 * receives protocol-confirmed accepted bytes, including partial writes.
 * A malformed callback may have unobservable external consequences.
 * The counter is initialized after validating the error_site pointer. It
 * points to eight writable bytes in host byte order; no natural alignment
 * is required (use memcpy to read from packed host storage).
 * Other ABI output-buffer guarantees are unchanged.
 * The sink and counters must be valid, distinct from all other buffers. */
typedef int32_t (*syntrel_entry_io_fn)(
    const uint8_t* args,uint64_t args_size,uint8_t* output,uint64_t output_size,
    uint64_t steps,uint64_t call_depth,uint32_t bigint_bits,uint64_t bigint_live_bytes,
    uint64_t blob_bytes,uint64_t blob_live_bytes,uint64_t list_elements,uint64_t list_live_bytes,
    uint64_t list_work_bytes,uint64_t* peak_bigint_bytes,uint64_t* peak_blob_bytes,
    uint64_t* peak_list_bytes,uint64_t* charged_list_work,const syntrel_console_sink* sink,
    uint64_t io_bytes,void* io_written,uint32_t* error_site);
int32_t syntrel_entry_io(
    const uint8_t* args,uint64_t args_size,uint8_t* output,uint64_t output_size,
    uint64_t steps,uint64_t call_depth,uint32_t bigint_bits,uint64_t bigint_live_bytes,
    uint64_t blob_bytes,uint64_t blob_live_bytes,uint64_t list_elements,uint64_t list_live_bytes,
    uint64_t list_work_bytes,uint64_t* peak_bigint_bytes,uint64_t* peak_blob_bytes,
    uint64_t* peak_list_bytes,uint64_t* charged_list_work,const syntrel_console_sink* sink,
    uint64_t io_bytes,void* io_written,uint32_t* error_site);
#ifdef __cplusplus
}
#endif
#endif
