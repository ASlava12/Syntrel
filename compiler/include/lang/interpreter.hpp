#pragma once
#include "lang/mir.hpp"
#include <map>
#include "lang/native_abi.h"

namespace lang {
struct ExecutionMetrics {
    // Charged payload of retained arbitrary Int registers across frames;
    // excludes host allocator metadata and short-lived operation buffers.
    std::size_t peak_bigint_bytes{};
    std::size_t peak_blob_bytes{};
    std::size_t peak_list_bytes{};
    std::size_t list_work_bytes{};
    // Interpreter-only diagnostic, not a language resource budget: logical
    // dynamic payload transported by copies rather than moves on CFG edges.
    std::size_t interpreter_edge_copy_payload{};
    std::uint64_t io_written_bytes{};
};

enum class FileAccess {Unavailable,Local,LocalWithStdin};
enum class ProcessAccess {Unavailable,Local};

// The interpreter has an explicit call stack. Overflow policies are typed;
// resource limits are diagnostic failures, not user-visible Result values.
Value interpret(const VerifiedModule& module, std::string_view entry,
                const std::vector<Value>& arguments = {}, ExecutionLimits limits = {},
                ExecutionMetrics* metrics = nullptr,const new_lang_console_sink* sink=nullptr,
                FileAccess files=FileAccess::Unavailable,ProcessAccess processes=ProcessAccess::Unavailable);
// The private REPL entry transports interpreter Values directly. Shared
// identities never enter the packed external ABI.
// High 32 bits of interpreter callable IDs select a retained REPL module.
// Slot zero is reserved for standalone interpreter calls.
using CellModules = std::map<std::uint32_t,std::shared_ptr<const VerifiedModule>>;
Value interpret_cell(const VerifiedModule& module,const std::vector<Value>& bindings,
                     ExecutionLimits limits={},const new_lang_console_sink* sink=nullptr,
                     const CellModules* retained=nullptr,std::uint32_t slot=0);
}
