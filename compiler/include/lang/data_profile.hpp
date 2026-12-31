#pragma once
#include <cstdint>

namespace lang::detail {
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
