#pragma once
#include <atomic>
#include <cstdint>

namespace lang::tasks {
// Native code reads the same aligned word with an LLVM monotonic load.
// Use explicit storage, not the implementation-defined layout of atomic<T>.
class Cancellation {
#if !defined(__cpp_lib_atomic_ref) && defined(__clang__)
    // Older Android libc++ lacks atomic_ref. Keep the same word and ordering.
    static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr));
    alignas(4) uint32_t flag=0;
public:
    void request() { __atomic_store_n(&flag, 1u, __ATOMIC_SEQ_CST); }
    bool requested() { return __atomic_load_n(&flag, __ATOMIC_RELAXED)!=0; }
#else
    using Word=std::atomic_ref<uint32_t>;
    static_assert(Word::is_always_lock_free && Word::required_alignment>=4);
    alignas(Word::required_alignment) uint32_t flag=0;
public:
    void request() { Word(flag).store(1); }
    bool requested() { return Word(flag).load(std::memory_order_relaxed)!=0; }
#endif
    const uint32_t* address() const { return &flag; }
};

// Set only for the lifetime of a worker. File-only programs need no
// dependency on the task launcher.
inline thread_local Cancellation* cancellation=nullptr;
inline bool cancelled() {
    return cancellation && cancellation->requested();
}
}
