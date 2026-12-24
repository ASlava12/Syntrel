#include "lang/call_trace.hpp"
#include <stdint.h>

extern "C" uint32_t* new_lang_trace_exchange(uint32_t* buffer) noexcept {
    return lang::detail::CallTrace::exchange(buffer);
}
extern "C" void new_lang_trace_join(const uint32_t* slot,const uint32_t* child,uint32_t caller) noexcept {
    lang::detail::CallTrace::join(slot,child,caller);
}
extern "C" void new_lang_trace_frame(const uint32_t* slot,uint32_t caller) noexcept {
    lang::detail::CallTrace::record(slot,caller);
}

extern "C" uint32_t* new_lang_trace_exchange_v1(uint32_t* buffer) noexcept {
    static_assert(lang::detail::CallTrace::words==33);
    return lang::detail::CallTrace::exchange(buffer);
}
