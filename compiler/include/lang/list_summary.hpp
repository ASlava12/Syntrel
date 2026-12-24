#pragma once
#include <algorithm>
#include <bit>
#include <cstddef>
#include <vector>

namespace lang::detail {
// Optional segment tree for non-invertible aggregates (maxima and saturated
// lengths). Build only when a replacement can lower a maximum. Appends update
// the list's totals directly; catch up their suffix on the next replacement.
template<class Summary>
struct ListSummary {
    static constexpr std::size_t chunk=32;
    std::vector<Summary> nodes;
    std::size_t indexed{};
    static std::size_t required(std::size_t count) {
        return 2*std::bit_ceil((count+chunk-1)/chunk);
    }
    template<class Item>
    Summary replace(std::size_t count,std::size_t index,Item item) {
        auto size=required(count);
        if (nodes.size()<size) {
            nodes=std::vector<Summary>(size);
            indexed=0;
        }
        auto leaves=nodes.size()/2;
        auto update=[&](std::size_t first,std::size_t last) {
            for (auto block=first;block<=last;++block) {
                Summary sum{};
                for (auto i=block*chunk;i<std::min(count,(block+1)*chunk);++i) sum+=item(i);
                nodes[leaves+block]=sum;
            }
            first+=leaves;last+=leaves;
            while (first>1) {
                first/=2;last/=2;
                for (auto i=first;i<=last;++i) {
                    nodes[i]=nodes[2*i];
                    nodes[i]+=nodes[2*i+1];
                }
            }
        };
        if (indexed<count) update(indexed/chunk,(count-1)/chunk);
        if (indexed==count || index/chunk<indexed/chunk) update(index/chunk,index/chunk);
        indexed=count;
        return nodes[1];
    }
};
}
