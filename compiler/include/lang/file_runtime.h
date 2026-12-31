#pragma once
#include "lang/blob_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

syntrel_blob* syntrel_tcp_blocks(syntrel_blob_context*,syntrel_blob*,uint64_t,uint64_t,uint64_t,syntrel_blob*,
                                  const uint8_t*,uint64_t,uint64_t*,uint64_t*,uint64_t*);
syntrel_blob* syntrel_tcp_range(syntrel_blob_context*,syntrel_blob*,uint64_t,uint64_t,uint64_t,uint64_t,
                                  uint64_t*,uint64_t*,uint64_t*);
syntrel_blob* syntrel_tcp_io(syntrel_blob_context*,syntrel_blob*,uint64_t,uint64_t,uint64_t*,uint64_t*,uint64_t*);
syntrel_blob* syntrel_tcp_exchange(syntrel_blob_context*,syntrel_blob*,uint64_t,uint64_t,uint64_t*,uint64_t*);
syntrel_blob* syntrel_tcp_pair(syntrel_blob_context*,syntrel_blob*,syntrel_blob*,uint64_t,uint64_t,uint64_t*,uint64_t*);

enum syntrel_file_status {
    SYNTREL_FILE_OK, SYNTREL_FILE_UNAVAILABLE, SYNTREL_FILE_INVALID_PATH,
    SYNTREL_FILE_NOT_FOUND, SYNTREL_FILE_PERMISSION_DENIED, SYNTREL_FILE_NOT_REGULAR,
    SYNTREL_FILE_TOO_LARGE, SYNTREL_FILE_INVALID_UTF8, SYNTREL_FILE_IO_FAILURE,
    SYNTREL_FILE_BUDGET, SYNTREL_FILE_MEMORY, SYNTREL_FILE_TIMED_OUT, SYNTREL_FILE_NO_SPACE,
    SYNTREL_FILE_PUBLISHED_CLEANUP_ERROR, SYNTREL_FILE_SIZE_CHANGED
};

typedef struct syntrel_file_result {
    uint32_t status;
    uint32_t reserved;
    uint64_t offset;
} syntrel_file_result;

/* Preserve pre-existing status numbers, including the two runtime limits. */
enum { SYNTREL_FILE_TIMEOUT_TAG = SYNTREL_FILE_IO_FAILURE, SYNTREL_FILE_NO_SPACE_TAG = SYNTREL_FILE_TIMEOUT_TAG + 1,
       SYNTREL_FILE_PUBLISHED_CLEANUP_TAG = SYNTREL_FILE_NO_SPACE_TAG + 1 };
uint64_t syntrel_stream_default_size(syntrel_blob_context*);
int32_t syntrel_stdin_begin_timed(syntrel_blob_context*,uint64_t size,uint32_t timeout_ms);
int32_t syntrel_stdin_begin(syntrel_blob_context*,uint64_t size);
int32_t syntrel_stream_begin(syntrel_blob_context*,const uint8_t* path,uint64_t path_size,uint64_t size);
enum syntrel_read_mode { SYNTREL_READ_BYTES, SYNTREL_READ_TEXT, SYNTREL_READ_LINE };
/* Return the existing token of a bound stream without changing its mode. */
enum { SYNTREL_HANDOFF_BYTES = 3, SYNTREL_HANDOFF_TEXT = 4 };
uint64_t syntrel_stream_bind(syntrel_blob_context*,uint32_t mode,uint64_t max_bytes);
syntrel_blob* syntrel_reader_next(syntrel_blob_context*,uint64_t* remaining,syntrel_file_result*,
                                    uint64_t token,uint32_t text);
syntrel_blob* syntrel_stream_pull(syntrel_blob_context*,uint64_t* remaining,syntrel_file_result*,
                                    uint32_t depth,uint32_t mode,uint64_t max_bytes);
syntrel_blob* syntrel_stream_next(syntrel_blob_context*,uint64_t* remaining,uint32_t* status);
syntrel_blob* syntrel_stream_line_limited(syntrel_blob_context*,uint64_t* remaining,syntrel_file_result*,uint64_t max_bytes);
syntrel_blob* syntrel_stream_line_next(syntrel_blob_context*,uint64_t* remaining,syntrel_file_result*);
syntrel_blob* syntrel_stream_text_next(syntrel_blob_context*,uint64_t* remaining,syntrel_file_result*);
void syntrel_stream_end(syntrel_blob_context*);
void syntrel_stream_end_parent(syntrel_blob_context*);
syntrel_blob* syntrel_files_read(syntrel_blob_context*,const uint8_t* path,uint64_t path_size,
                                  uint64_t* remaining,int32_t text,syntrel_file_result*);
syntrel_blob* syntrel_files_read_at(syntrel_blob_context*,const uint8_t* path,uint64_t path_size,
                                    uint64_t* remaining,syntrel_file_result*,uint64_t offset,uint64_t count);
syntrel_blob* syntrel_files_read_limited(syntrel_blob_context*,const uint8_t* path,uint64_t path_size,
                                          uint64_t* remaining,int32_t text,syntrel_file_result*,uint64_t max_bytes);
uint32_t syntrel_files_group_masked(syntrel_blob_context*,syntrel_blob* const* paths,uint32_t count,
                                     uint32_t text_mask,uint32_t checked,uint64_t* remaining,
                                     syntrel_file_result* outcomes,syntrel_blob** values);
uint32_t syntrel_files_group(syntrel_blob_context*,syntrel_blob* const* paths,uint32_t count,
                              uint32_t text_mask,int32_t propagate,uint64_t* remaining,
                              syntrel_file_result* outcomes,syntrel_blob** values);
uint32_t syntrel_files_commit_blocks(const uint8_t* path,uint64_t path_size,const uint8_t* slots,uint64_t count,
                                     uint64_t* remaining,uint64_t expected,const uint8_t* prefix,uint64_t prefix_size,uint32_t replace);
uint32_t syntrel_files_write_blocks(const uint8_t* path,uint64_t path_size,const uint8_t* slots,uint64_t count,
                                    uint64_t* remaining,uint32_t sync_data);
uint32_t syntrel_files_create_bytes(const uint8_t* path,uint64_t path_size,const uint8_t* data,uint64_t size,
                                    uint64_t* remaining);
uint32_t syntrel_files_remove_if(const uint8_t* path,uint64_t path_size,const uint8_t* expected,uint64_t size,
                                 uint64_t* remaining);
uint32_t syntrel_files_commit(const uint8_t* path,uint64_t path_size,const uint8_t* data,uint64_t size,
                              uint64_t* remaining,uint64_t expected,const uint8_t* prefix,uint64_t prefix_size,uint32_t replace);
uint32_t syntrel_files_append(const uint8_t* path,uint64_t path_size,const uint8_t* data,
                              uint64_t size,uint64_t* remaining,uint64_t expected_size);
uint32_t syntrel_files_write_with_sync(const uint8_t* path,uint64_t path_size,const uint8_t* data,
                                       uint64_t size,uint64_t* remaining,uint32_t sync_data);
uint32_t syntrel_files_write(const uint8_t* path,uint64_t path_size,const uint8_t* data,
                              uint64_t size,uint64_t* remaining);

#ifdef __cplusplus
}
#endif
