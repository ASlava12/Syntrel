#pragma once
#include "lang/mir.hpp"

namespace lang::detail {
inline constexpr char iteration_file[]="<core:iteration>";
inline constexpr char numbered_next_name[]="<core:numbered_next>";
inline constexpr char range_step_message[]="range step must not be zero";
inline bool iteration_core(const Function& fn) {
    return fn.span.file==iteration_file;
}
}
