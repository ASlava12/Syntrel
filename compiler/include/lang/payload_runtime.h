#ifndef NEW_LANG_PAYLOAD_RUNTIME_H
#define NEW_LANG_PAYLOAD_RUNTIME_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Compiler-owned internal ABI. Physical references and logical charges are
 * deliberately separate: an immutable List allocation pins dynamic children
 * once, but every logical occurrence charges its complete cached payload.
 * Domains are optional; no List-only artifact links the BigInt/blob runtime. */
typedef struct new_lang_payload_account {
    uint64_t limit, live, peak;
} new_lang_payload_account;
/* Callbacks operate on valid same-invocation handles, are infallible and
 * must never throw. Physical pin/unpin do not change logical accounts. */
typedef struct new_lang_payload_ops {
    uint64_t (*measure)(const void*);
    void (*pin)(void*);
    void (*unpin)(void* context, void*);
} new_lang_payload_ops;
typedef struct new_lang_payload_domain {
    void* context;
    new_lang_payload_account* account;
    const new_lang_payload_ops* ops;
    uint64_t value_limit; /* bits for Int, bytes for Text/Bytes */
} new_lang_payload_domain;
enum new_lang_payload_kind {
    NEW_LANG_PAYLOAD_BIG=0, NEW_LANG_PAYLOAD_BLOB=1, NEW_LANG_PAYLOAD_LIST=2
};
typedef struct new_lang_payload_charge {
    uint64_t bigint, blob, list;
} new_lang_payload_charge;
/* Every released ref denotes an actually retained logical occurrence.
 * The compiler proves this invariant; raw pointers are not user input. */
typedef struct new_lang_payload_ref {
    void* value;
    uint32_t kind;
} new_lang_payload_ref;

#ifdef __cplusplus
}
#endif
#endif
