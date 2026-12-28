#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lang::tcp {
struct Registry;
using Context=std::shared_ptr<Registry>;
struct Reply {
    std::uint64_t status=1, value=0;
    std::string bytes{};
};
// Retain the immutable bytes only after peer and queue validation. The owner
// also releases the logical payload charge when the last queued reference dies.
struct NativeBuffers;
struct WriteSource {
    void* state{};
    std::shared_ptr<const char> (*retain)(void*){};
    // Only the socket queue can own native references directly. Background
    // file work continues to use retain and its independent lifetime.
    NativeBuffers* native{};
};
// Only the event-loop thread may inspect or change execution budgets.
// Reservation ownership ends on delivery, server close or context teardown.
struct ReadRange { uint64_t offset,count; };
struct ReadBudget {
    uint64_t maximum{};
    uint64_t* remaining{};
    void* state{};
    std::shared_ptr<void> (*reserve)(void*,uint64_t){};
    const ReadRange* range{};
};
// Only spans move to the worker. WriteSource retains the path, prefix and
// every immutable block independently of subsequent edits to the source List.
struct Commit {
    uint64_t expected=0;
    std::string_view prefix;
    std::vector<std::string_view> blocks;
};
Reply exchange(Context&,std::string_view,std::uint64_t op,std::uint64_t token,WriteSource source={},std::string_view tail={},ReadBudget budget={},Commit* commit=nullptr);
}
