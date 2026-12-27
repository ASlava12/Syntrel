#pragma once
#include <algorithm>
#include <cstdint>
#include <string_view>

namespace lang::detail {
enum class FloatSpelling { Valid, Digit, Separator, LeadingZero, Trailing };

inline FloatSpelling check_float_spelling(std::string_view text) {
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

// Given a validated decimal, produce a bounded, NUL-terminated input for
// both APFloat and the locale-independent runtime conversion. In binary64
// a rounding midpoint is m*2^k with m < 2^54 and k >= -1075. For k < 0
// its exact decimal coefficient is m*5^(-k), at most 768 digits. Positive
// k needs at most 309 digits. Thus no midpoint can lie strictly inside an
// 800-digit prefix interval. One sticky digit distinguishes an exact tie
// from a nonzero tail. The same bounds cover binary32.
struct FloatDecimal {
    static constexpr std::size_t precision=800;
    char data[precision+10]; // sign, dot, sticky, e, exponent sign, 3 digits, NUL
    std::size_t size=0;

    explicit FloatDecimal(std::string_view text) {
        if (text.front()=='-') data[size++]='-';
        std::uint64_t before=0,zeros=0;
        bool fraction=false,sticky=false;
        std::size_t i=0,kept=0;
        for (;i<text.size();++i) {
            char c=text[i];
            if (c=='e' || c=='E') break;
            if (c=='.') {fraction=true;continue;}
            if (c=='_' || c=='-' || c=='+') continue;
            if (!fraction) ++before;
            if (!kept && c=='0') {++zeros;continue;}
            if (kept==precision) {sticky|=c!='0';continue;}
            if (kept==1) data[size++]='.';
            data[size++]=c;
            ++kept;
        }
        if (!kept) {
            data[size++]='0';
            data[size]='\0';
            return;
        }
        if (sticky) data[size++]='1';

        // Scientific exponent = explicit exponent + before - zeros - 1.
        // Cancel opposing terms before clamping. Either offset is bounded
        // by PTRDIFF_MAX, so a saturated uint64 magnitude dominates it.
        bool negative=false;
        std::uint64_t exponent=0;
        if (i<text.size()) {
            ++i;
            negative=text[i]=='-';
            if (negative || text[i]=='+') ++i;
            for (;i<text.size();++i) {
                if (text[i]=='_') continue;
                auto digit=static_cast<unsigned>(text[i]-'0');
                if (exponent>(UINT64_MAX-digit)/10) {exponent=UINT64_MAX;break;}
                exponent=exponent*10+digit;
            }
        }
        auto positive=before;
        auto negative_offset=zeros+1;
        auto& term=negative?negative_offset:positive;
        term+=std::min(exponent,UINT64_MAX-term);
        if (positive!=negative_offset) {
            data[size++]='e';
            if (positive<negative_offset) data[size++]='-';
            auto magnitude=positive<negative_offset?negative_offset-positive:positive-negative_offset;
            auto n=static_cast<unsigned>(std::min<std::uint64_t>(magnitude,999));
            if (n>=100) data[size++]=static_cast<char>('0'+n/100);
            if (n>=10) data[size++]=static_cast<char>('0'+n/10%10);
            data[size++]=static_cast<char>('0'+n%10);
        }
        data[size]='\0';
    }
};
}
