#pragma once
#include "lang/blob_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

enum new_lang_file_status {
    NEW_LANG_FILE_OK, NEW_LANG_FILE_UNAVAILABLE, NEW_LANG_FILE_INVALID_PATH,
    NEW_LANG_FILE_NOT_FOUND, NEW_LANG_FILE_PERMISSION_DENIED, NEW_LANG_FILE_NOT_REGULAR,
    NEW_LANG_FILE_TOO_LARGE, NEW_LANG_FILE_INVALID_UTF8, NEW_LANG_FILE_IO_FAILURE,
    NEW_LANG_FILE_BUDGET, NEW_LANG_FILE_MEMORY, NEW_LANG_FILE_TIMED_OUT, NEW_LANG_FILE_NO_SPACE,
    NEW_LANG_FILE_PUBLISHED_CLEANUP_ERROR
};

typedef struct new_lang_file_result {
    uint32_t status;
    uint32_t reserved;
    uint64_t offset;
} new_lang_file_result;

/* Preserve pre-existing status numbers, including the two runtime limits. */
enum { NEW_LANG_FILE_TIMEOUT_TAG = NEW_LANG_FILE_IO_FAILURE, NEW_LANG_FILE_NO_SPACE_TAG = NEW_LANG_FILE_TIMEOUT_TAG + 1,
       NEW_LANG_FILE_PUBLISHED_CLEANUP_TAG = NEW_LANG_FILE_NO_SPACE_TAG + 1 };
uint64_t new_lang_stream_default_size(new_lang_blob_context*);
int32_t new_lang_stdin_begin_timed(new_lang_blob_context*,uint64_t size,uint32_t timeout_ms);
int32_t new_lang_stdin_begin(new_lang_blob_context*,uint64_t size);
int32_t new_lang_stream_begin(new_lang_blob_context*,const uint8_t* path,uint64_t path_size,uint64_t size);
enum new_lang_read_mode { NEW_LANG_READ_BYTES, NEW_LANG_READ_TEXT, NEW_LANG_READ_LINE };
/* Return the existing token of a bound stream without changing its mode. */
enum { NEW_LANG_HANDOFF_BYTES = 3, NEW_LANG_HANDOFF_TEXT = 4 };
uint64_t new_lang_stream_bind(new_lang_blob_context*,uint32_t mode,uint64_t max_bytes);
new_lang_blob* new_lang_reader_next(new_lang_blob_context*,uint64_t* remaining,new_lang_file_result*,
                                    uint64_t token,uint32_t text);
new_lang_blob* new_lang_stream_pull(new_lang_blob_context*,uint64_t* remaining,new_lang_file_result*,
                                    uint32_t depth,uint32_t mode,uint64_t max_bytes);
new_lang_blob* new_lang_stream_next(new_lang_blob_context*,uint64_t* remaining,uint32_t* status);
new_lang_blob* new_lang_stream_line_limited(new_lang_blob_context*,uint64_t* remaining,new_lang_file_result*,uint64_t max_bytes);
new_lang_blob* new_lang_stream_line_next(new_lang_blob_context*,uint64_t* remaining,new_lang_file_result*);
new_lang_blob* new_lang_stream_text_next(new_lang_blob_context*,uint64_t* remaining,new_lang_file_result*);
void new_lang_stream_end(new_lang_blob_context*);
void new_lang_stream_end_parent(new_lang_blob_context*);
new_lang_blob* new_lang_files_read(new_lang_blob_context*,const uint8_t* path,uint64_t path_size,
                                  uint64_t* remaining,int32_t text,new_lang_file_result*);
new_lang_blob* new_lang_files_read_limited(new_lang_blob_context*,const uint8_t* path,uint64_t path_size,
                                          uint64_t* remaining,int32_t text,new_lang_file_result*,uint64_t max_bytes);
uint32_t new_lang_files_group_masked(new_lang_blob_context*,new_lang_blob* const* paths,uint32_t count,
                                     uint32_t text_mask,uint32_t checked,uint64_t* remaining,
                                     new_lang_file_result* outcomes,new_lang_blob** values);
uint32_t new_lang_files_group(new_lang_blob_context*,new_lang_blob* const* paths,uint32_t count,
                              uint32_t text_mask,int32_t propagate,uint64_t* remaining,
                              new_lang_file_result* outcomes,new_lang_blob** values);
uint32_t new_lang_files_write_with_sync(const uint8_t* path,uint64_t path_size,const uint8_t* data,
                                       uint64_t size,uint64_t* remaining,uint32_t sync_data);
uint32_t new_lang_files_write(const uint8_t* path,uint64_t path_size,const uint8_t* data,
                              uint64_t size,uint64_t* remaining);

#ifdef __cplusplus
}
#endif
