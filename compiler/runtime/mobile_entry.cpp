// The library exports only its platform-specific entry points. All Syntrel
// runtime symbols, including the underlying packed entry, stay private.
#include "lang/execution_limits.hpp"
#include "lang/native_abi.h"
#include "lang/stack_bounds.hpp"

extern "C" uint64_t syntrel_stack_floor(uint64_t frame) noexcept {
    return lang::detail::stack_floor(frame);
}

extern "C" int32_t SYN_LIMITED(const uint8_t* input, uint64_t size, uint8_t* output,
                               uint64_t capacity, uint64_t steps, uint64_t depth, uint32_t* site) {
    constexpr lang::ExecutionLimits limits{};
    if (!site) return SYNTREL_BAD_ARGUMENT;
    *site = 0;
    if (!output || (!input && size)) return SYNTREL_BAD_ARGUMENT;
#if defined(SYN_LIST)
    return syntrel_entry_lists(input, size, output, capacity, steps, depth,
        limits.bigint_bits, limits.bigint_live_bytes, limits.blob_bytes, limits.blob_live_bytes,
        limits.list_elements, limits.list_live_bytes, limits.list_work_bytes,
        nullptr, nullptr, nullptr, nullptr, site);
#elif defined(SYN_BLOB)
    return syntrel_entry_values(input, size, output, capacity, steps, depth,
        limits.bigint_bits, limits.bigint_live_bytes, limits.blob_bytes, limits.blob_live_bytes,
        nullptr, nullptr, site);
#elif defined(SYN_BIG)
    return syntrel_entry_big(input, size, output, capacity, steps, depth,
        limits.bigint_bits, limits.bigint_live_bytes, nullptr, site);
#else
    return syntrel_entry(input, size, output, capacity, steps, depth, site);
#endif
}

extern "C" int32_t SYN_CALL(const uint8_t* input, uint64_t size, uint8_t* output,
                            uint64_t capacity, uint32_t* site) {
    constexpr lang::ExecutionLimits limits{};
    return SYN_LIMITED(input, size, output, capacity, limits.steps, limits.call_depth, site);
}
