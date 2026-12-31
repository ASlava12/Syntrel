#pragma once
#include "lang/file_runtime.h"
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace lang::files {
// This is a read target. read_block also accounts for current live memory
// and remaining I/O credits on each pull, including on bound readers.
constexpr uint64_t automatic_chunk_size(uint64_t maximum) {
    constexpr uint64_t target=64*1024;
    return maximum<target?maximum:target;
}
struct ReadResult {
    syntrel_file_status status;
    std::string bytes{};
    uint64_t offset{};
    bool empty_line{}; // An empty record is distinct from EOF.
    uint64_t scalars{UINT64_MAX}; // Validated Text only, excluding any pending suffix.
};
struct Readers;
using Streams=std::shared_ptr<Readers>;
bool begin_stdin(Streams&,uint64_t size,uint64_t maximum,bool allowed,
                 std::optional<uint32_t> timeout_ms=std::nullopt);
bool begin(Streams&,std::string_view path,uint64_t size,uint64_t maximum);
uint64_t bind_reader(Streams&,uint32_t mode,uint64_t limit);
ReadResult read_bound(Streams&,uint64_t space,uint64_t& remaining,uint64_t token,bool text);
ReadResult pull(Streams&,uint64_t headroom,uint64_t& remaining,uint32_t depth,uint32_t mode,uint64_t max_bytes);
ReadResult next_line(Streams&,uint64_t headroom,uint64_t& remaining,uint64_t max_bytes=UINT64_MAX);
ReadResult next_text(Streams&,uint64_t headroom,uint64_t& remaining);
ReadResult next(Streams&,uint64_t headroom,uint64_t& remaining);
void end(Streams&);
void end_parent(Streams&);
// Optional rendezvous after opening a regular file. A gated read must
// match its advertised length and never grows its allocation beyond it.
struct ReadGate {
    void* state{};
    bool (*allow)(void*,uint64_t){};
};
ReadResult read_at(std::string_view path,uint64_t offset,uint64_t count,uint64_t maximum,uint64_t headroom,uint64_t& remaining,ReadGate gate={});
ReadResult read(std::string_view path,uint64_t maximum,uint64_t headroom,uint64_t& remaining,bool text,ReadGate gate={});
// Scoped workers only see immutable paths and private byte buffers.
void read_group_masked(const std::string_view* paths,uint32_t count,uint32_t text_mask,uint32_t checked,
                       uint64_t maximum,uint64_t headroom,uint64_t& remaining,ReadResult* results);
void read_group(const std::string_view* paths,uint32_t count,uint32_t text_mask,bool propagate,
                uint64_t maximum,uint64_t headroom,uint64_t& remaining,ReadResult* results);
// Borrowed for one synchronous operation. Blocks are immutable through the last write.
struct Blocks {
    const void* source;
    std::size_t count;
    std::string_view (*at)(const void*,std::size_t);
};
syntrel_file_status commit_blocks(std::string_view path,Blocks blocks,uint64_t& remaining,uint64_t expected,
                                  std::string_view prefix,bool replace,bool remove=false);
syntrel_file_status remove_if(std::string_view path,std::string_view expected,uint64_t& remaining);
syntrel_file_status write_blocks(std::string_view path,Blocks blocks,uint64_t& remaining,bool sync_data,bool exclusive=false);
syntrel_file_status create_bytes(std::string_view path,std::string_view bytes,uint64_t& remaining);
syntrel_file_status append(std::string_view path,std::string_view bytes,uint64_t& remaining,uint64_t expected,
                           std::string_view prefix={},bool replace=false);
syntrel_file_status write(std::string_view path,std::string_view bytes,uint64_t& remaining,bool sync_data=false);
}
