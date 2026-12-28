// Compile with -Icompiler/runtime. On macOS measure actual malloc blocks too.
#include "blob_cache.hpp"
#include <cstdio>
#include <vector>
#ifdef __APPLE__
#include <malloc/malloc.h>
#endif

int main() {
    std::vector<std::unique_ptr<syntrel_blob>> nodes;
    for (unsigned i=0;i<100000;++i) {
        auto node=std::make_unique<syntrel_blob>();
        node->data="alpha.test";
        nodes.push_back(std::move(node));
    }
    std::printf("sizeof=%zu count=%zu\n",sizeof(syntrel_blob),nodes.size());
#ifdef __APPLE__
    std::size_t total=0;
    for (const auto& node:nodes) total+=malloc_size(node.get());
    std::printf("node allocations=%zu bytes\n",total);
#endif
}
