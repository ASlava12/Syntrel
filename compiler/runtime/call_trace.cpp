#include "lang/call_trace.hpp"
#include <stdint.h>

extern "C" void syntrel_process_failure_v2(const uint32_t* slot,uint64_t low,uint64_t high,
                                      uint64_t length,uint32_t flags,uint32_t caller) noexcept {
    lang::detail::ProcessFailure::record(slot,low,high,length,flags,caller);
}

extern "C" uint32_t* syntrel_trace_exchange(uint32_t* buffer) noexcept {
    return lang::detail::CallTrace::exchange(buffer);
}
extern "C" void syntrel_trace_join(const uint32_t* slot,const uint32_t* child,uint32_t caller) noexcept {
    lang::detail::CallTrace::join(slot,child,caller);
}
extern "C" void syntrel_trace_frame(const uint32_t* slot,uint32_t caller) noexcept {
    lang::detail::CallTrace::record(slot,caller);
}

extern "C" uint32_t* syntrel_trace_exchange_v1(uint32_t* buffer) noexcept {
    static_assert(lang::detail::CallTrace::words==33);
    return lang::detail::CallTrace::exchange(buffer);
}
