// Only the disposable race probe references this archive member. The first
// worker writes here, other workers read from the generated LLVM callback.
#include <cstdint>

extern "C" {
std::uint32_t syntrel_tsan_control = 0;
void syntrel_tsan_control_write(std::uint32_t index) {
    if (index==0) syntrel_tsan_control=1;
}
}
