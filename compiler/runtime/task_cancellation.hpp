#pragma once
#include <atomic>
#include <cstdint>

namespace lang::tasks {
// Native code reads the same aligned word with an LLVM monotonic load.
// Use explicit storage, not the implementation-defined layout of atomic<T>.
class Cancellation {
    using Word=std::atomic_ref<uint32_t>;
    static_assert(Word::is_always_lock_free && Word::required_alignment>=4);
    alignas(Word::required_alignment) uint32_t flag=0;
public:
    void request() { Word(flag).store(1); }
    bool requested() { return Word(flag).load(std::memory_order_relaxed)!=0; }
    const uint32_t* address() const { return &flag; }
};

// Set only for the lifetime of a worker. File-only programs need no
// dependency on the task launcher.
inline thread_local Cancellation* cancellation=nullptr;
inline bool cancelled() {
    return cancellation && cancellation->requested();
}
}
