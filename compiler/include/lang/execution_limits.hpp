#pragma once
#include <cstddef>
#include <cstdint>

namespace lang {
inline constexpr unsigned default_bigint_bits=65536;
// Widths in APInt and the runtime ABI are uint32_t. The product
// preflight may need a temporary of up to limit + 3 signed bits.
inline constexpr unsigned maximum_bigint_bits=UINT32_MAX-3;
inline constexpr std::size_t default_blob_bytes=4*1024*1024;
// Signed slice offsets and the trailing NUL must fit one allocation.
inline constexpr std::size_t maximum_blob_bytes=PTRDIFF_MAX-1;
inline constexpr std::size_t default_list_elements=65536;
inline constexpr std::size_t maximum_text_join_parts=256;
inline constexpr std::size_t list_logical_header_charge=32, list_logical_slot_base_charge=32;
// UINT64_MAX denotes overflow in the logical payload accounting.
// A logical budget can exceed the physical address space of a 32-bit target.
// Allocation limits are checked separately before accessing any slot.
inline constexpr std::uint64_t maximum_list_elements=
    (UINT64_MAX-1-list_logical_header_charge)/list_logical_slot_base_charge;
// Shared default resource policy: interpreter, JIT, native process launcher.
// No LLVM types or host runtime dependencies.
struct ExecutionLimits {
    // Local CLI execution grows on demand. Embedders and package checks
    // retain the bounded default policy unless they choose another one.
    static constexpr ExecutionLimits application() {
        ExecutionLimits limits;
        limits.steps=limits.io_bytes=limits.file_io_bytes=UINT64_MAX;
        limits.process_attempts=UINT64_MAX;
        limits.call_depth=SIZE_MAX;
        limits.list_work_bytes=SIZE_MAX;
        // These are representation ceilings, not reservations. Payloads
        // grow on demand, subject to allocation checks in each runtime.
        limits.bigint_bits=maximum_bigint_bits;
        limits.blob_bytes=maximum_blob_bytes;
        limits.list_elements=static_cast<std::size_t>(maximum_list_elements>SIZE_MAX?SIZE_MAX:maximum_list_elements);
        limits.bigint_live_bytes=limits.blob_live_bytes=limits.list_live_bytes=SIZE_MAX;
        return limits;
    }
    friend bool operator==(const ExecutionLimits&,const ExecutionLimits&)=default;
    std::uint64_t steps{1'000'000};
    std::size_t call_depth{1024};
    unsigned bigint_bits{default_bigint_bits};
    std::size_t bigint_live_bytes{8*1024*1024};
    std::size_t blob_bytes{default_blob_bytes};
    std::size_t blob_live_bytes{8*1024*1024};
    std::size_t list_elements{default_list_elements};
    std::size_t list_live_bytes{16*1024*1024};
    std::size_t list_work_bytes{512*1024*1024};
    std::uint64_t io_bytes{16*1024*1024};
    std::uint64_t file_io_bytes{16*1024*1024};
    std::uint64_t process_attempts{128};
    std::uint32_t output_timeout_ms{};
    std::uint32_t wall_ms{};
    bool trace_calls{}; // generate caller locations on runtime failures
};
}
