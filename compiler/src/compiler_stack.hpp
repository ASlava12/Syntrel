#pragma once
#include "lang/mir.hpp"
#include "compiler_worker.hpp"
#include "lang/stack_bounds.hpp"
#include <exception>
#include <optional>
#include <type_traits>

namespace lang::compiler_stack {
// Only restart passes that read immutable input and build private results.
// Nothing in this helper runs user code or publishes partial work.
struct Retry { bool unknown_bounds=false; };

// Parsed and resolved Type trees return to the caller. Their by-value copy,
// validation and destruction still use its stack, even after a retry on a
// larger worker. Reserve space for diagnostics and the enclosing passes.
inline thread_local std::size_t caller_type_capacity{};
inline std::size_t type_capacity() {
    if (caller_type_capacity) return caller_type_capacity;
#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
    const auto floor=detail::stack_floor(0);
#ifdef _WIN32
    unsigned char marker;
    const auto frame=reinterpret_cast<std::uintptr_t>(&marker);
#else
    const auto frame=reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
#endif
    constexpr std::size_t reserve=64*1024;
    // Allow a KiB per level for recursive consumers of the returned tree.
    // The parser, resolver and native decoder guard their larger frames.
    if (floor!=UINT64_MAX && frame>floor && frame-floor>reserve)
        return (frame-floor-reserve)/1024;
#endif
    return 256;
}
struct TypeScope {
    std::size_t previous=caller_type_capacity;
    explicit TypeScope(std::size_t capacity) {caller_type_capacity=capacity;}
    ~TypeScope() {caller_type_capacity=previous;}
};

class Guard {
    mutable std::uintptr_t floor_{};
public:
    void check() const {
#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
        if (!floor_) floor_=detail::stack_floor(0);
        if (floor_==UINT64_MAX) throw Retry{true};
#ifdef _WIN32
        unsigned char marker;
        const auto frame=reinterpret_cast<std::uintptr_t>(&marker);
#else
        const auto frame=reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
#endif
        // Reserve room for the next group of large checker frames and
        // destructors in addition to the runtime's unwind margin.
        // ASan expands local storage and instruments the exception unwinder.
        // Leave enough room to throw Retry before entering another resolver.
        constexpr std::size_t reserve=[] {
#if defined(__SANITIZE_ADDRESS__)
            return 1024*1024;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
            return 1024*1024;
#endif
#endif
            return 192*1024;
        }();
        if (frame<=floor_ || frame-floor_<=reserve) throw Retry{};
#endif
    }
};

template<class Work>
auto run(Work work) -> std::invoke_result_t<Work&> {
    try {
        return work();
    } catch (const Retry&) {}
    // Wait for each attempt before looking at its result or starting
    // another. The work closure and all referenced inputs stay alive.
    struct Attempt {
        Work& work;
        std::size_t capacity;
        std::optional<std::invoke_result_t<Work&>> result;
        std::exception_ptr error;
    };
    for (std::size_t bytes=8*1024*1024;bytes<=PTRDIFF_MAX;bytes*=2) {
        Attempt state{work,type_capacity(),{},{}};
        auto attempt=[&] {
            TypeScope scope(state.capacity);
            try { state.result.emplace(state.work()); }
            catch (const Retry& retry) {
                if (retry.unknown_bounds) state.error=std::current_exception();
            }
            catch (...) { state.error=std::current_exception(); }
        };
        if (!run_worker(bytes,attempt)) break;
        if (state.error) {
            try { std::rethrow_exception(state.error); }
            catch (const Retry&) { throw Diagnostic("E_LIMIT","cannot determine compiler stack bounds"); }
        }
        if (state.result) return std::move(*state.result);
    }
    throw Diagnostic("E_LIMIT","cannot allocate compiler stack");
}
}
