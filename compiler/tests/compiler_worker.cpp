#include "../src/compiler_worker.hpp"
#include "lang/stack_bounds.hpp"
#include <cstdint>
#include <cstdio>

int main() {
    constexpr std::size_t reserve = 8 * 1024 * 1024;
    std::size_t completed = 0;
    auto probe = [&] {
        unsigned char marker;
        const auto frame = reinterpret_cast<std::uintptr_t>(&marker);
        const auto floor = lang::detail::stack_floor(0);
        if (floor < frame && frame - floor > reserve / 2) ++completed;
    };
    for (unsigned i = 0; i < 16; ++i) {
        if (!lang::compiler_stack::run_worker(reserve, probe) || completed != i + 1)
            return 1;
    }
#if defined(_WIN64)
    if (lang::compiler_stack::run_worker(std::size_t{1} << 32, probe)) return 2;
#endif
    std::puts("compiler worker: ok");
}
