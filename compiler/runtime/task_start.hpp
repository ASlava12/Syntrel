#pragma once
#include "wake_pipe.hpp"
#include <cerrno>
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
#if defined(__unix__) || defined(__APPLE__)
    int reader=-1,writer=-1;
    bool stopped=false;
#endif
public:
    explicit Start(unsigned count):remaining(count) {}
#if defined(__unix__) || defined(__APPLE__)
    ~Start() {
        // The parent has joined every worker before destroying the group.
        if (reader>=0) ::close(reader);
        if (writer>=0) ::close(writer);
    }
    int cancel_fd() {
        std::lock_guard lock(mutex);
        if (stopped) return -1;
        if (reader<0) detail::wake_pipe(reader,writer);
        return reader;
    }
#endif
    void cancel() {
        leave();
#if defined(__unix__) || defined(__APPLE__)
        std::lock_guard lock(mutex);
        if (stopped) return;
        stopped=true;
        if (writer<0) return;
        // The only write to an empty pipe. Never drain it: all level-triggered
        // queues see cancellation, including ones registered after this write.
        ssize_t n;
        do { n=::write(writer,"!",1); } while (n<0 && errno==EINTR);
        if (n!=1) {
            ::close(writer); // EOF also wakes every waiter.
            writer=-1;
        }
#endif
    }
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
