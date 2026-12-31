#pragma once
#include "lang/blob_runtime.h"
#include "lang/list_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

enum syntrel_child_status {
    SYNTREL_CHILD_OK, SYNTREL_CHILD_UNAVAILABLE, SYNTREL_CHILD_INVALID_PATH, SYNTREL_CHILD_INVALID_ARGUMENT,
    SYNTREL_CHILD_NOT_FOUND, SYNTREL_CHILD_PERMISSION_DENIED, SYNTREL_CHILD_ARGUMENTS_TOO_LARGE,
    SYNTREL_CHILD_SPAWN_FAILED, SYNTREL_CHILD_IO_FAILURE, SYNTREL_CHILD_TIMED_OUT, SYNTREL_CHILD_OUTPUT_LIMIT,
    SYNTREL_CHILD_MEMORY
};

typedef struct syntrel_child_outcome {
    uint32_t status, signaled, detail, reserved;
    uint64_t argument_index;
    syntrel_blob* standard_output;
    syntrel_blob* standard_error;
} syntrel_child_outcome;

typedef struct syntrel_pipeline_outcome {
    syntrel_child_outcome capture;
    uint64_t stage;
    syntrel_list* statuses;
} syntrel_pipeline_outcome;

uint64_t syntrel_child_start(syntrel_blob_context*,const syntrel_blob*,const syntrel_list*,uint32_t,uint32_t,
                             const syntrel_blob*,uint64_t,uint64_t*);
syntrel_blob* syntrel_child_pull(syntrel_blob_context*,uint64_t,uint32_t,uint32_t,uint64_t*,uint64_t*);
void syntrel_child_release(syntrel_blob_context*,uint64_t);

/* has_timeout is 0 for an indefinite wait, 1 for any explicit UInt[32],
 * including 0 (immediate timeout) and UINT32_MAX. */
int32_t syntrel_child_pipeline_optional(const syntrel_list* commands,uint32_t has_timeout,uint32_t timeout_ms,
    const syntrel_blob* input,syntrel_blob_context*,syntrel_list_context*,const syntrel_list_descriptor*,
    syntrel_pipeline_outcome*);
int32_t syntrel_child_pipeline_bounded(const syntrel_list* commands,uint32_t has_timeout,uint32_t timeout_ms,
    uint64_t max_output_bytes,const syntrel_blob* input,syntrel_blob_context*,syntrel_list_context*,const syntrel_list_descriptor*,
    syntrel_pipeline_outcome*);
void syntrel_child_capture_optional(const syntrel_blob* executable,const syntrel_list* arguments,
    uint32_t has_timeout,uint32_t timeout_ms,const syntrel_blob* input,syntrel_blob_context*,syntrel_child_outcome*);
void syntrel_child_shell_options(const syntrel_blob* command,const syntrel_blob* directory,
    uint32_t has_timeout,uint32_t timeout_ms,uint64_t tail_bytes,const syntrel_blob* input,
    const syntrel_list* environment,uint32_t discard_stderr,syntrel_blob_context*,syntrel_child_outcome*);
void syntrel_child_shell_env(const syntrel_blob* command,const syntrel_blob* directory,
    uint32_t has_timeout,uint32_t timeout_ms,uint64_t tail_bytes,const syntrel_blob* input,
    const syntrel_list* environment,syntrel_blob_context*,syntrel_child_outcome*);
void syntrel_child_shell(const syntrel_blob* command,const syntrel_blob* directory,
    uint32_t has_timeout,uint32_t timeout_ms,uint64_t tail_bytes,const syntrel_blob* input,syntrel_blob_context*,syntrel_child_outcome*);
void syntrel_child_capture_bounded(const syntrel_blob* executable,const syntrel_list* arguments,
    uint32_t has_timeout,uint32_t timeout_ms,uint64_t max_output_bytes,const syntrel_blob* input,syntrel_blob_context*,syntrel_child_outcome*);

/* Timed entry points retained for previously compiled objects. */
int32_t syntrel_child_pipeline(const syntrel_list* commands,uint32_t timeout_ms,const syntrel_blob* input,
    syntrel_blob_context*,syntrel_list_context*,const syntrel_list_descriptor*,syntrel_pipeline_outcome*);

/* Arguments must be verified List[Text] slots. The invocation owns the
 * returned Bytes handles on success. A critical failure ends the invocation. */
void syntrel_child_capture(const syntrel_blob* executable,const syntrel_list* arguments,
    uint32_t timeout_ms,syntrel_blob_context*,syntrel_child_outcome*);
void syntrel_child_capture_input(const syntrel_blob* executable,const syntrel_list* arguments,
    uint32_t timeout_ms,const syntrel_blob* input,syntrel_blob_context*,syntrel_child_outcome*);

#ifdef __cplusplus
}
#endif
