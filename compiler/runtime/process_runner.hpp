#pragma once
#include "lang/call_trace.hpp"
#include "lang/process_abi.h"
#include <string_view>

namespace lang::process_host {
int process_error(std::string_view code,std::string_view message);
int run_process(const syntrel_process_metadata&,syntrel_process_entry_fn,int argc,char** argv,
                detail::TraceExchange exchange=nullptr);
}
