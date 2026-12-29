#pragma once
#include "lang/child_process.h"
#include <functional>
#include <optional>
#include <span>
#include <vector>
#include <string>
#include <string_view>

namespace lang::child_process {
#ifdef LANG_LINUX_STANDALONE_CAPTURE
void prepare_inherited_descriptors();
#endif
struct Termination {
    uint32_t signaled{};
    uint8_t code{};
    uint32_t signal{};
};
struct Capture {
    syntrel_child_status status{SYNTREL_CHILD_UNAVAILABLE};
    bool signaled{};
    uint32_t detail{};
    uint64_t argument_index{};
    std::string standard_output{},standard_error{};
    uint64_t stage{UINT64_MAX};
    std::vector<Termination> statuses{};
};
// Arguments must remain stable through validation and launch.
using ArgumentAt=std::string_view(*)(const void*,std::size_t);
struct Command {
    std::string_view executable;
    const void* arguments;
    std::size_t count;
    ArgumentAt argument_at;
};
// Internal streaming consumer. Drain stderr without retaining it and
// deliver stdout synchronously while continuing to feed stdin.
using OutputSink=std::function<void(std::string_view)>;
Capture stream(const Command& command,std::string_view input,const OutputSink& sink);
Capture pipeline(std::span<const Command> commands,std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,
                 uint64_t headroom,std::string_view input);
Capture capture(std::string_view executable,const void* arguments,std::size_t count,ArgumentAt argument_at,
                std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,uint64_t headroom,std::string_view input={});
}
