#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace lang::process_host {
// Shared by process groups and private staging directories. Register before
// acquiring a resource. Serialize changes in ownership with deadline cleanup.
// Keep bulk I/O outside the guard so a stalled transfer can be interrupted.
class DeadlineCleanup {
    inline static DeadlineCleanup* head_{};
    inline static std::mutex lock_;
    DeadlineCleanup* next_;
    void* owner_;
    void (*stop_)(void*);
public:
    static auto guard() { return std::lock_guard(lock_); }
    DeadlineCleanup(void* owner,void (*stop)(void*)):owner_(owner),stop_(stop) {
        auto held=guard();
        next_=head_;
        head_=this;
    }
    DeadlineCleanup(const DeadlineCleanup&)=delete;
    DeadlineCleanup& operator=(const DeadlineCleanup&)=delete;
    ~DeadlineCleanup() {
        auto held=guard();
        stop_(owner_);
        auto** link=&head_;
        while (*link!=this) link=&(*link)->next_;
        *link=next_;
    }
    [[noreturn]] static void expire() {
        auto held=guard();
        for (auto* batch=head_;batch;batch=batch->next_) batch->stop_(batch->owner_);
        // The program may be stuck in either output stream. Never flush here.
        std::_Exit(124);
    }
};

// Only used by standalone launchers, never by embedded invocations or REPL.
class ProcessDeadline {
    using Clock=std::chrono::steady_clock;
    std::mutex lock_;
    std::condition_variable changed_;
    Clock::time_point end_;
    bool done_{};
    std::thread worker_;
public:
    void start(uint32_t ms) {
        if (!ms) return;
        end_=Clock::now()+std::chrono::milliseconds(ms);
        worker_=std::thread([this] {
            std::unique_lock held(lock_);
            if (!changed_.wait_until(held,end_,[this]{return done_;})) DeadlineCleanup::expire();
        });
    }
    ~ProcessDeadline() {stop();}
    void stop() {
        if (!worker_.joinable()) return;
        {
            std::lock_guard held(lock_);
            if (Clock::now()>=end_) DeadlineCleanup::expire();
            done_=true;
        }
        changed_.notify_one();
        worker_.join();
    }
};
}
