#pragma once
// Force-include only when compiling tcp.cpp for the sequential Edge benchmark.
// Each worker has one reactor. The launcher stops it via SIGTERM, so counters
// live in a shared mapping read by the runner after the worker exits.
#define SYNTREL_TCP_TIMING
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <sys/mman.h>
#include <unistd.h>

namespace lang::tcp::timing {
using Clock=std::chrono::steady_clock;
constexpr size_t bins=8192;
struct Histogram {
    uint64_t counts[3][bins];
    void record(size_t phase,Clock::duration elapsed) {
        auto slot=std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()/250;
        ++counts[phase][slot>=static_cast<int64_t>(bins)?bins-1:slot];
    }
};

inline Histogram* open_histogram() {
    char name[]="tcp-times-XXXXXX";
    int fd=::mkstemp(name);
    if (fd<0 || ::ftruncate(fd,sizeof(Histogram))) std::abort();
    void* memory=::mmap(nullptr,sizeof(Histogram),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    ::close(fd);
    if (memory==MAP_FAILED) std::abort();
    return static_cast<Histogram*>(memory);
}

struct Sample {
    Clock::time_point batch,read,sending{};
    uint64_t replies=0;
    void begin_write() {
        if (sending==Clock::time_point{}) sending=Clock::now();
    }
    void finish() {
        auto done=Clock::now();
        static thread_local auto* histogram=open_histogram();
        auto start=std::exchange(sending,Clock::time_point{});
        if (++replies<=100) return; // match the client's per-connection warmup
        histogram->record(0,read-batch);
        histogram->record(1,start-read);
        histogram->record(2,done-start);
    }
};
}
