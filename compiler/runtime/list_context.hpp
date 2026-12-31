#pragma once
#include "lang/list_runtime.h"
#include "lang/data_profile.hpp"

struct syntrel_list_context {
    uint64_t maximum,work_limit,work{},physical{};
    syntrel_payload_account account;
    syntrel_payload_domain big{},blob{};
    int32_t status{SYNTREL_OK};
    syntrel_list* head{};
    syntrel_list_builder* builders{};
    uint64_t rejected_work{},rejected_live{},charged_live{};
    lang::detail::CostKind rejected_mode{};
    uint64_t physical_limit{64u*1024*1024};
};
