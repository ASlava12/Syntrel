#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>

namespace lang::tasks {
// One rendezvous per scoped group. A departing sibling or a startup
// failure releases all waiters, including workers that have not arrived.
class Start {
    std::mutex mutex;
    std::condition_variable changed;
    unsigned remaining;
    bool broken=false;
    std::optional<uint64_t> tick;
public:
    explicit Start(unsigned count):remaining(count) {}
    void leave() {
        std::lock_guard lock(mutex);
        if (!tick) {
            broken=true;
            changed.notify_all();
        }
    }
    std::optional<uint64_t> arrive(uint32_t ms) {
        std::unique_lock lock(mutex);
        if (broken || tick) return {};
        if (--remaining==0) {
            auto now=std::chrono::steady_clock::now().time_since_epoch();
            tick=std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
            changed.notify_all();
        } else if (!changed.wait_for(lock,std::chrono::milliseconds(ms),[&]{return broken || tick.has_value();})) {
            broken=true;
            changed.notify_all();
        }
        return tick;
    }
};
inline thread_local Start* start=nullptr;
}
