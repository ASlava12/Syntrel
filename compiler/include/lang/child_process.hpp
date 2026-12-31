#pragma once
#include "lang/child_process.h"
#include <functional>
#include <optional>
#include <memory>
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
    std::optional<std::string_view> directory{}; // Explicit shell command only.
    std::span<const std::string_view> environment{};
    bool discard_stderr=false;
};
// A single owner drives the child without a worker thread. Closing early
// cancels the group and reaps its leader. No argument views survive open().
struct Read {
    enum class Kind { Pending, Data, Finished, Failed };
    Kind kind;
    std::string bytes{};
    Termination exit{};
    syntrel_child_status error{SYNTREL_CHILD_OK};
};
class Reader {
    struct State;
    std::unique_ptr<State> state_;
public:
    Reader();
    ~Reader();
    Reader(const Reader&)=delete;
    Reader& operator=(const Reader&)=delete;
    Capture open(const Command&,std::string input,std::optional<uint32_t> timeout_ms={},
                 uint64_t max_output_bytes=UINT64_MAX);
    // A zero wait makes one nonblocking poll. The overall timeout is
    // independent of this wait and is checked whenever the reader runs.
    Read next(std::optional<uint32_t> wait_ms={},uint64_t chunk_size=8192);
    bool fed() const;
    void close();
};
struct Registry;
using Context=std::shared_ptr<Registry>;
struct Reply {
    uint64_t status=SYNTREL_CHILD_UNAVAILABLE,value=0;
    std::string bytes{};
};
Reply start(Context&,const Command&,std::string_view,std::optional<uint32_t>,uint64_t,std::shared_ptr<void>);
Reply pull(Context&,uint64_t,std::optional<uint32_t>,uint64_t);
void release(Context&,uint64_t);
// Internal streaming consumer. Drain stderr without retaining it and
// deliver stdout synchronously while continuing to feed stdin.
using OutputSink=std::function<void(std::string_view)>;
Capture stream(const Command& command,std::string_view input,const OutputSink& sink);
Capture pipeline(std::span<const Command> commands,std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,
                 uint64_t headroom,std::string_view input);
Capture shell(std::string_view command,std::string_view directory,std::optional<uint32_t> timeout_ms,
              uint64_t tail_bytes,uint64_t maximum_blob,uint64_t headroom,std::string_view input,
              const void* environment=nullptr,std::size_t count=0,ArgumentAt at=nullptr,bool discard_stderr=false);
Capture capture(std::string_view executable,const void* arguments,std::size_t count,ArgumentAt argument_at,
                std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,uint64_t headroom,std::string_view input={});
}
