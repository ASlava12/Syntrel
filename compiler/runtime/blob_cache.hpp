#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <string_view>

struct syntrel_blob {
    // Published bytes never move. Large ranges can outlive their source node,
    // including across a task handoff. Only private buffers enter BlobCache.
    using Shared=std::shared_ptr<const std::string>;
    static constexpr std::size_t share_min=65536;
    std::string_view data;
    std::variant<std::string,Shared> storage;
    std::string& buffer() { return std::get<std::string>(storage); }
    const Shared* shared() const { return std::get_if<Shared>(&storage); }
    void publish() {
        auto& bytes=buffer();
        if (bytes.size()>=share_min) {
            storage=std::make_shared<const std::string>(std::move(bytes));
            data=**shared();
        } else data=bytes;
    }
    // The owner alone changes the reference count. Readers only populate
    // a vacant high word, and cannot overwrite a carry from retain().
    std::uint32_t low{1};
    mutable std::atomic<std::uint32_t> high{};
    static constexpr std::uint32_t cached=1u<<31;

    // With at least three bytes charged per owner, even UINT64_MAX bytes
    // allow fewer than 2^63 refs. There is also room for temporary pins
    // from a transfer (at most SIZE_MAX / sizeof(pointer) on 64-bit).
    // For shorter values keep both words available for references.
    bool cacheable() const { return data.size()>=3; }
    void reset(std::uint64_t count) {
        low=1;
        high.store(cacheable() && count<cached?cached|std::uint32_t(count):0,
                   std::memory_order_relaxed);
    }
    void retain() {
        if (++low) return;
        auto upper=high.load(std::memory_order_relaxed);
        if (cacheable() && (upper&cached)) upper=0;
        high.store(upper+1,std::memory_order_relaxed);
    }
    // Return true for the last owner only.
    bool release() {
        if (low>1) { --low; return false; }
        auto upper=high.load(std::memory_order_relaxed);
        if (low--==0) {
            high.store(upper-1,std::memory_order_relaxed);
            return false;
        }
        return !upper || (cacheable() && (upper&cached));
    }
    std::uint64_t cached_scalars() const {
        if (data.empty()) return 0;
        auto upper=high.load(std::memory_order_relaxed);
        if (cacheable() && (upper&cached)) return upper&~cached;
        return UINT64_MAX;
    }
    void remember(std::uint64_t count) const {
        if (!cacheable() || count>=cached) return;
        std::uint32_t empty=0;
        high.compare_exchange_strong(empty,cached|std::uint32_t(count),std::memory_order_relaxed);
    }
    syntrel_blob *previous{},*next{};
};

namespace lang::detail {
// Released heap-backed strings, oldest first. A shared capacity budget
// accommodates different string allocation granularities across platforms.
class BlobCache {
    using Node=std::unique_ptr<syntrel_blob>;
    std::array<Node,4> nodes{};
    std::size_t count=0,bytes=0;

    Node remove(std::size_t index) noexcept {
        auto result=std::move(nodes[index]);
        bytes-=result->buffer().capacity();
        --count;
        for (;index<count;++index) nodes[index]=std::move(nodes[index+1]);
        return result;
    }
public:
    static constexpr std::size_t limit=2048;
    std::size_t capacity() const noexcept { return bytes; }

    Node take(std::uint64_t size) noexcept {
        if (size<=std::string{}.capacity() || size>limit) return {};
        auto best=count;
        for (std::size_t i=0;i<count;++i) {
            auto capacity=nodes[i]->buffer().capacity();
            if (capacity<size || capacity>2*size) continue;
            if (best==count || capacity<nodes[best]->buffer().capacity()) best=i;
        }
        if (best==count) return {};
        return remove(best);
    }
    void put(Node node) noexcept {
        auto capacity=node->buffer().capacity();
        if (capacity>limit) return;
        while (count==nodes.size() || capacity>limit-bytes) remove(0);
        bytes+=capacity;
        nodes[count++]=std::move(node);
    }
};
}
