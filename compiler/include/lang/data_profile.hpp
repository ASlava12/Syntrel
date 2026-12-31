#pragma once
#include <cstdint>

namespace lang::detail {
// Appending, inserting and concatenating can keep the list header while
// replacing its slot buffer. A zero-byte sample means spare space sufficed.
struct SlotCosts {
    static constexpr std::uint64_t unmeasured=UINT64_MAX;
    std::uint64_t buffers{},reserved{},copied{};
    bool measured{};
    void add(std::uint64_t allocation,std::uint64_t moved) {
        if (allocation==unmeasured) return;
        measured=true;
        if (!allocation) return;
        if (buffers!=UINT64_MAX) ++buffers;
        auto accumulate=[](auto& total,auto n){total=n>UINT64_MAX-total?UINT64_MAX:total+n;};
        accumulate(reserved,allocation);
        accumulate(copied,moved);
    }
    template<class Stream> void print(Stream& out) const {
        if (measured) out<<"    new slot buffers: "<<buffers<<" | reserved "<<reserved
                         <<" bytes | old slots copied "<<copied<<" bytes\n";
    }
};
// Shared between instrumented LLVM code, the JIT recorder and the standalone
// launcher. None and Update are internal to instruction selection.
enum class CostKind : std::uint32_t { None, Text, Bytes, Materialize, Reuse, Update, Shift, Detach, Compare, Workers };
constexpr const char* cost_mode(CostKind kind) {
    switch (kind) {
    case CostKind::Text: case CostKind::Bytes:return "output";
    case CostKind::Materialize:return "materialize";
    case CostKind::Reuse:return "reuse";
    case CostKind::Shift:return "shift";
    case CostKind::Detach:return "detach";
    case CostKind::Compare:return "compare";
    case CostKind::Workers:return "group total";
    default:return "unknown";
    }
}
}
