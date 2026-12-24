#pragma once
#include "lang/call_trace.hpp"
#include "lang/process_abi.h"
#include <string_view>

namespace lang::process_host {
int process_error(std::string_view code,std::string_view message);
int run_process(const new_lang_process_metadata&,new_lang_process_entry_fn,int argc,char** argv,
                detail::TraceExchange exchange=nullptr);
}
