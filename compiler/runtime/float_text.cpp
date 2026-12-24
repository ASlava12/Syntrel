#include "lang/float_runtime.h"
#include "lang/float_spelling.hpp"

#include <bit>
#include <cerrno>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <limits>
#include <locale.h>
#ifdef __APPLE__
#include <xlocale.h>
#endif

namespace {
struct NumericLocale {
#ifdef _WIN32
    _locale_t value=_create_locale(LC_NUMERIC,"C");
    ~NumericLocale() {if (value) _free_locale(value);}
#else
    locale_t value=newlocale(LC_NUMERIC_MASK,"C",nullptr);
    ~NumericLocale() {if (value) freelocale(value);}
#endif
};

struct TextEnvironment {
    int caller_errno=errno;
    std::fenv_t caller{};
    new_lang_float_scope scope{};
    bool saved=std::feholdexcept(&caller)==0;
    bool ready=false;

    TextEnvironment() {
        if (saved) {
            new_lang_float_enter(&scope,nullptr);
            ready=std::fesetround(FE_TONEAREST)==0;
        }
    }
    ~TextEnvironment() {
        if (saved) {
            new_lang_float_leave(&scope);
            std::fesetenv(&caller);
        }
        errno=caller_errno;
    }
};

template<class Float> Float direct_parse(const char* input,char** end,const NumericLocale& locale) {
#ifdef _WIN32
    if constexpr (sizeof(Float)==4) return _strtof_l(input,end,locale.value);
    else return _strtod_l(input,end,locale.value);
#else
    if constexpr (sizeof(Float)==4) return strtof_l(input,end,locale.value);
    else return strtod_l(input,end,locale.value);
#endif
}
template<class Float> int write_decimal(char* output,std::size_t capacity,Float value,int digits,const NumericLocale& locale) {
#ifdef __APPLE__
    return snprintf_l(output,capacity,locale.value,"%.*g",digits,static_cast<double>(value));
#elif defined(_WIN32)
    return _snprintf_l(output,capacity,"%.*g",locale.value,digits,static_cast<double>(value));
#else
    auto previous=uselocale(locale.value);
    if (!previous) return -1;
    auto count=std::snprintf(output,capacity,"%.*g",digits,static_cast<double>(value));
    (void)uselocale(previous);
    return count;
#endif
}
std::uint64_t magnitude_mask(std::uint32_t width) {
    return width==32?0x7fffffffull:0x7fffffffffffffffull;
}
std::uint64_t infinity_bits(std::uint32_t width) {
    return width==32?0x7f800000ull:0x7ff0000000000000ull;
}
const NumericLocale& numeric_locale() {
    static const NumericLocale locale;
    return locale;
}
}

int32_t new_lang_float_parse(const uint8_t* input,uint64_t size,uint32_t width,uint64_t* out) {
    if (!out || (width!=32 && width!=64)) return NEW_LANG_FLOAT_TEXT_INTERNAL;
    if (size>NEW_LANG_FLOAT_TEXT_MAX_INPUT) return NEW_LANG_FLOAT_TEXT_TOO_LONG;
    if (!size || !input) return NEW_LANG_FLOAT_TEXT_INVALID;
    const std::string_view text(reinterpret_cast<const char*>(input),static_cast<std::size_t>(size));
    if (text=="inf" || text=="+inf" || text=="-inf" || text=="nan") {
        const auto sign=magnitude_mask(width)+1;
        *out=text=="nan"?(width==32?0x7fc00000ull:0x7ff8000000000000ull):
                         infinity_bits(width)|(text=="-inf"?sign:0);
        return NEW_LANG_FLOAT_TEXT_OK;
    }
    using namespace lang::detail;
    if (check_float_spelling(text)!=FloatSpelling::Valid) return NEW_LANG_FLOAT_TEXT_INVALID;
    char spelling[NEW_LANG_FLOAT_TEXT_MAX_INPUT+1];
    std::size_t length=0;
    for (char c:text) if (c!='_') spelling[length++]=c;
    spelling[length]='\0';
    const TextEnvironment environment;
    const auto& locale=numeric_locale();
    if (!environment.ready || !locale.value) return NEW_LANG_FLOAT_TEXT_INTERNAL;
    char* end=nullptr;
    auto bits=width==32?std::uint64_t(std::bit_cast<uint32_t>(direct_parse<float>(spelling,&end,locale))):
                       std::bit_cast<uint64_t>(direct_parse<double>(spelling,&end,locale));
    if (end!=spelling+length) return NEW_LANG_FLOAT_TEXT_INTERNAL;
    if ((bits&magnitude_mask(width))>=infinity_bits(width)) return NEW_LANG_FLOAT_TEXT_RANGE;
    *out=bits;
    return NEW_LANG_FLOAT_TEXT_OK;
}

namespace {
template<class Float,class Bits> uint32_t format_finite(Bits bits,uint8_t* output) {
    const TextEnvironment environment;
    const auto& locale=numeric_locale();
    if (!environment.ready || !locale.value) return 0;
    char spelling[NEW_LANG_FLOAT_TEXT_CAPACITY];
    const auto value=std::bit_cast<Float>(bits);
    // Pick the first correctly rounded %g spelling whose direct parse
    // reproduces the input. max_digits10 bounds both the loop and the text.
    for (int digits=1;digits<=std::numeric_limits<Float>::max_digits10;++digits) {
        int count=write_decimal(spelling,sizeof(spelling),value,digits,locale);
        if (count<=0 || static_cast<std::size_t>(count)>=sizeof(spelling)) return 0;
        char* end=nullptr;
        if (std::bit_cast<Bits>(direct_parse<Float>(spelling,&end,locale))!=bits || end!=spelling+count) continue;
        auto length=static_cast<uint32_t>(count);
        if (std::string_view(spelling,length).find_first_of(".eE")==std::string_view::npos) {
            if (length+2>sizeof(spelling)) return 0;
            spelling[length++]='.';
            spelling[length++]='0';
        }
        std::memcpy(output,spelling,length);
        return length;
    }
    return 0;
}
}

uint32_t new_lang_float_format(uint64_t bits,uint32_t width,uint8_t* output) {
    if (!output || (width!=32 && width!=64)) return 0;
    const auto magnitude=bits&magnitude_mask(width);
    const auto negative=(bits&(magnitude_mask(width)+1))!=0;
    std::string_view special;
    if (!magnitude) special=negative?"-0.0":"0.0";
    else if (magnitude>infinity_bits(width)) special="nan";
    else if (magnitude==infinity_bits(width)) special=negative?"-inf":"inf";
    if (!special.empty()) {
        std::memcpy(output,special.data(),special.size());
        return static_cast<uint32_t>(special.size());
    }
    if (width==32) return format_finite<float>(static_cast<uint32_t>(bits),output);
    return format_finite<double>(bits,output);
}
