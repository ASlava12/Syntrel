#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>

namespace lang::detail {
using TraceExchange=std::uint32_t* (*)(std::uint32_t*) noexcept;
inline constexpr char trace_exchange_symbol[]="new_lang_trace_exchange_v1";
// One count followed by the nearest caller sites. A saturated count of
// limit+1 records truncation. No allocation or source strings in the hot path.
struct CallTrace {
    static constexpr unsigned limit=32,words=limit+1;
    static constexpr const char* label(bool truncated) {
        return truncated?"called from (older calls omitted)":"called from";
    }
#if defined(__GNUC__)
    __attribute__((visibility("hidden")))
#endif
    inline static thread_local std::uint32_t* current=nullptr;
    static std::uint32_t* exchange(std::uint32_t* buffer) noexcept {
        return std::exchange(current,buffer);
    }
    std::uint32_t buffer[words];
    std::uint32_t* previous;
    TraceExchange remote;
    std::uint32_t* previous_remote{};
    explicit CallTrace(TraceExchange bind=nullptr):previous(exchange(buffer)),remote(bind) {
        buffer[0]=0;
        if (remote) previous_remote=remote(buffer);
    }
    ~CallTrace() {
        if (remote) remote(previous_remote);
        exchange(previous);
    }
    CallTrace(const CallTrace&)=delete;
    CallTrace& operator=(const CallTrace&)=delete;
    static void record(const std::uint32_t* slot,std::uint32_t caller) noexcept {
        // Only a synthetic callee can deliberately reuse its caller's
        // location. Equal locations in recursive user calls are distinct.
        if (!current || !caller || (slot && *slot==caller && !current[0])) return;
        auto& n=current[0];
        if (n<limit) current[++n]=caller;
        else n=limit+1;
    }
    static void join(const std::uint32_t* slot,const std::uint32_t* child,std::uint32_t caller) noexcept {
        if (!current) return;
        std::copy_n(child,1+std::min(child[0],limit),current);
        record(slot,caller);
    }
    template<class Show> static void visit(Show show) {
        if (!current) return;
        for (unsigned i=1;i<=std::min(current[0],limit);++i)
            show(current[i],label(i==limit && current[0]>limit));
    }
};
}
