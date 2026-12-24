#pragma once
#include "lang/list_runtime.h"

struct new_lang_list_context {
    uint64_t maximum,work_limit,work{},physical{};
    new_lang_payload_account account;
    new_lang_payload_domain big{},blob{};
    int32_t status{NEW_LANG_OK};
    new_lang_list* head{};
    new_lang_list_builder* builders{};
    uint64_t physical_limit{64u*1024*1024};
};
