#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

struct syntrel_blob {
    std::string data;
    // Only successful validation populates this memo. The bytes are immutable
    // while published, so concurrent readers can compute the same count.
    mutable std::atomic<std::uint64_t> scalars{UINT64_MAX};
    std::uint64_t refs{1};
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
        bytes-=result->data.capacity();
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
            auto capacity=nodes[i]->data.capacity();
            if (capacity<size || capacity>2*size) continue;
            if (best==count || capacity<nodes[best]->data.capacity()) best=i;
        }
        if (best==count) return {};
        return remove(best);
    }
    void put(Node node) noexcept {
        auto capacity=node->data.capacity();
        if (capacity>limit) return;
        while (count==nodes.size() || capacity>limit-bytes) remove(0);
        bytes+=capacity;
        nodes[count++]=std::move(node);
    }
};
}
