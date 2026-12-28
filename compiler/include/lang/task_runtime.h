#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
uint32_t syntrel_task_cancelled(void);
/* Non-null. Read atomically and never retain beyond the current invocation. */
const uint32_t* syntrel_task_cancel_flag(void);
typedef uint32_t (*syntrel_task_callback)(void*,uint32_t);
uint32_t syntrel_tasks_run(syntrel_task_callback worker,void* context,uint32_t count);
const void* syntrel_big_task_ops(void);
const void* syntrel_blob_task_ops(void);
const void* syntrel_list_task_ops(void);
typedef uint32_t (*syntrel_managed_callback)(void*,uint32_t,void*);
uint32_t syntrel_tasks_managed(syntrel_managed_callback,void*,uint32_t,
                                void*,const void*,void*,const void*,void*,const void*);
void* syntrel_task_context(void*,uint32_t);
void* syntrel_task_copy(void*,uint32_t,void*,uint32_t);
uint32_t syntrel_task_copy_status(void*);
#ifdef __cplusplus
}
#endif
