#pragma once
#include "lang/float_runtime.h"
#include <string_view>

namespace lang::detail {
enum class FloatSpelling { Valid, TooLong, Digit, Separator, LeadingZero, Trailing };

inline FloatSpelling check_float_spelling(std::string_view text) {
    if (text.size()>NEW_LANG_FLOAT_TEXT_MAX_INPUT) return FloatSpelling::TooLong;
    std::size_t offset=0;
    auto match=[&](char c) {
        if (offset<text.size() && text[offset]==c) {++offset;return true;}
        return false;
    };
    auto digit=[&] {return offset<text.size() && text[offset]>='0' && text[offset]<='9';};
    auto digits=[&] {
        if (!digit()) return FloatSpelling::Digit;
        do {
            ++offset;
            if (match('_') && !digit()) return FloatSpelling::Separator;
        } while (digit());
        return FloatSpelling::Valid;
    };
    if (!match('-')) (void)match('+');
    const auto integer_start=offset;
    if (auto result=digits();result!=FloatSpelling::Valid) return result;
    if (text[integer_start]=='0' && offset-integer_start>1) return FloatSpelling::LeadingZero;
    if (match('.')) {
        if (auto result=digits();result!=FloatSpelling::Valid) return result;
    }
    if (match('e') || match('E')) {
        if (!match('-')) (void)match('+');
        if (auto result=digits();result!=FloatSpelling::Valid) return result;
    }
    return offset==text.size()?FloatSpelling::Valid:FloatSpelling::Trailing;
}
}
