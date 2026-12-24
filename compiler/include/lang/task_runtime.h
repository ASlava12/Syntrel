#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
uint32_t new_lang_task_cancelled(void);
typedef uint32_t (*new_lang_task_callback)(void*,uint32_t);
uint32_t new_lang_tasks_run(new_lang_task_callback worker,void* context,uint32_t count);
const void* new_lang_big_task_ops(void);
const void* new_lang_blob_task_ops(void);
const void* new_lang_list_task_ops(void);
typedef uint32_t (*new_lang_managed_callback)(void*,uint32_t,void*);
uint32_t new_lang_tasks_managed(new_lang_managed_callback,void*,uint32_t,
                                void*,const void*,void*,const void*,void*,const void*);
void* new_lang_task_context(void*,uint32_t);
void* new_lang_task_copy(void*,uint32_t,void*,uint32_t);
uint32_t new_lang_task_copy_status(void*);
#ifdef __cplusplus
}
#endif
