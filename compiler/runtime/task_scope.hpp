#pragma once
#include <array>
#include <thread>
#include <stdexcept>

namespace lang::tasks {
// Workers write to disjoint slots. The parent observes them only after
// joining, in source order. The stop request is shared and cooperative.
template<class Work,class StopAfter,class Cancel>
void run_group(unsigned count,Work work,StopAfter stop_after,Cancel cancel) {
    std::array<std::thread,16> workers;
    if (count>workers.size()) throw std::length_error("too many scoped tasks");
    try {
        for (unsigned i=0;i<count;++i)
            workers[i]=std::thread([&,i]() noexcept {work(i);});
        for (unsigned i=0;i<count;++i) {
            workers[i].join();
            if (stop_after(i)) {
                cancel();
                break;
            }
        }
    } catch (...) {
        cancel();
        for (auto& worker:workers) if (worker.joinable()) worker.join();
        throw;
    }
    for (auto& worker:workers) if (worker.joinable()) worker.join();
}
}
