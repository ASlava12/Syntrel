#include "lang/float_runtime.h"
#include <bit>
#include <cerrno>
#include <cmath>

namespace {
template<class Float,class Bits>
Bits power_bits(Bits base,Bits exponent,Bits nan) {
    auto result=std::pow(std::bit_cast<Float>(base),std::bit_cast<Float>(exponent));
    return std::isnan(result)?nan:std::bit_cast<Bits>(result);
}
}

// Use one libm entry in all engines, even for constant operands. The
// interpreter may run directly inside a host with a different FP mode.
uint64_t new_lang_float_pow(uint64_t base,uint64_t exponent,uint32_t width) {
    const auto saved_errno=errno;
    new_lang_float_scope scope{};
    new_lang_float_enter(&scope,nullptr);
    auto result=width==32
        ?power_bits<float,uint32_t>(base,exponent,0x7fc00000u)
        :power_bits<double,uint64_t>(base,exponent,0x7ff8000000000000ull);
    new_lang_float_leave(&scope);
    errno=saved_errno;
    return result;
}
