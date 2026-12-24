#pragma once
#include "lang/blob_runtime.h"
#include "lang/list_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

enum new_lang_child_status {
    NEW_LANG_CHILD_OK, NEW_LANG_CHILD_UNAVAILABLE, NEW_LANG_CHILD_INVALID_PATH, NEW_LANG_CHILD_INVALID_ARGUMENT,
    NEW_LANG_CHILD_NOT_FOUND, NEW_LANG_CHILD_PERMISSION_DENIED, NEW_LANG_CHILD_ARGUMENTS_TOO_LARGE,
    NEW_LANG_CHILD_SPAWN_FAILED, NEW_LANG_CHILD_IO_FAILURE, NEW_LANG_CHILD_TIMED_OUT, NEW_LANG_CHILD_OUTPUT_LIMIT,
    NEW_LANG_CHILD_MEMORY
};

typedef struct new_lang_child_outcome {
    uint32_t status, signaled, detail, reserved;
    uint64_t argument_index;
    new_lang_blob* standard_output;
    new_lang_blob* standard_error;
} new_lang_child_outcome;

typedef struct new_lang_pipeline_outcome {
    new_lang_child_outcome capture;
    uint64_t stage;
    new_lang_list* statuses;
} new_lang_pipeline_outcome;

/* has_timeout is 0 for an indefinite wait, 1 for any explicit UInt[32],
 * including 0 (immediate timeout) and UINT32_MAX. */
int32_t new_lang_child_pipeline_optional(const new_lang_list* commands,uint32_t has_timeout,uint32_t timeout_ms,
    const new_lang_blob* input,new_lang_blob_context*,new_lang_list_context*,const new_lang_list_descriptor*,
    new_lang_pipeline_outcome*);
void new_lang_child_capture_optional(const new_lang_blob* executable,const new_lang_list* arguments,
    uint32_t has_timeout,uint32_t timeout_ms,const new_lang_blob* input,new_lang_blob_context*,new_lang_child_outcome*);

/* Timed entry points retained for previously compiled objects. */
int32_t new_lang_child_pipeline(const new_lang_list* commands,uint32_t timeout_ms,const new_lang_blob* input,
    new_lang_blob_context*,new_lang_list_context*,const new_lang_list_descriptor*,new_lang_pipeline_outcome*);

/* Arguments must be verified List[Text] slots. The invocation owns the
 * returned Bytes handles on success. A critical failure ends the invocation. */
void new_lang_child_capture(const new_lang_blob* executable,const new_lang_list* arguments,
    uint32_t timeout_ms,new_lang_blob_context*,new_lang_child_outcome*);
void new_lang_child_capture_input(const new_lang_blob* executable,const new_lang_list* arguments,
    uint32_t timeout_ms,const new_lang_blob* input,new_lang_blob_context*,new_lang_child_outcome*);

#ifdef __cplusplus
}
#endif
