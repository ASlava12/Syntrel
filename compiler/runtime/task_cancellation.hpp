#pragma once
#include <atomic>

namespace lang::tasks {
// Set only for the lifetime of a worker. File-only programs need no
// dependency on the task launcher.
inline thread_local const std::atomic<bool>* cancellation=nullptr;
inline bool cancelled() {
    return cancellation && cancellation->load(std::memory_order_relaxed);
}
}
