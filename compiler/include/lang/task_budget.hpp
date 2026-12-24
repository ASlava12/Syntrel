#pragma once
#include <cstdint>

namespace lang::tasks {
// Split in spawn order, assigning any remainder to the earliest workers.
inline uint64_t share(uint64_t total,unsigned i,unsigned n) {
    return total/n+(i<total%n);
}
}
