#pragma once
#include <algorithm>
#include <bit>
#include <span>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lang::decimal {
namespace detail {
// Little-endian base 10^9 or 2^32. All products, including carry and the
// accumulated digit, fit in uint64_t.
using Digits=std::vector<std::uint32_t>;
using View=std::span<const std::uint32_t>;
constexpr std::uint64_t decimal_base=1'000'000'000;
constexpr std::uint64_t binary_base=1ull<<32;

template<std::uint64_t source,std::uint64_t radix>
struct Converter {
    static void trim(Digits& a) {
        while (!a.empty() && !a.back()) a.pop_back();
    }
    static void add(Digits& a,View b,std::size_t offset=0) {
        if (b.empty()) return;
        if (a.size()<offset+b.size()) a.resize(offset+b.size());
        std::uint32_t carry=0;
        for (std::size_t i=0;i<b.size() || carry;++i) {
            if (offset+i==a.size()) a.push_back(0);
            auto n=static_cast<std::uint64_t>(a[offset+i])+carry+(i<b.size()?b[i]:0);
            carry=n>=radix;
            a[offset+i]=static_cast<std::uint32_t>(carry?n-radix:n);
        }
    }
    // The two subtractions in Karatsuba are both nonnegative.
    static void subtract(Digits& a,View b) {
        std::uint32_t borrow=0;
        for (std::size_t i=0;i<b.size() || borrow;++i) {
            auto n=static_cast<std::uint64_t>(borrow)+(i<b.size()?b[i]:0);
            borrow=a[i]<n;
            a[i]=static_cast<std::uint32_t>(a[i]+borrow*radix-n);
        }
        trim(a);
    }
    static Digits multiply(View a,View b) {
        while (!a.empty() && !a.back()) a=a.first(a.size()-1);
        while (!b.empty() && !b.back()) b=b.first(b.size()-1);
        if (a.empty() || b.empty()) return {};
        if (std::min(a.size(),b.size())<=32) {
            Digits out(a.size()+b.size());
            for (std::size_t i=0;i<a.size();++i) {
                std::uint64_t carry=0;
                for (std::size_t j=0;j<b.size();++j) {
                    auto n=static_cast<std::uint64_t>(a[i])*b[j]+out[i+j]+carry;
                    out[i+j]=static_cast<std::uint32_t>(n%radix);
                    carry=n/radix;
                }
                out[i+b.size()]=static_cast<std::uint32_t>(carry);
            }
            trim(out);
            return out;
        }
        auto split=std::max(a.size(),b.size())/2;
        auto lo=a.first(std::min(split,a.size())),hi=a.subspan(lo.size());
        auto left=b.first(std::min(split,b.size())),right=b.subspan(left.size());
        auto out=multiply(lo,left);
        if (hi.empty() || right.empty()) {
            add(out,hi.empty()?multiply(lo,right):multiply(hi,left),split);
            return out;
        }
        auto top=multiply(hi,right);
        Digits x(lo.begin(),lo.end()),y(left.begin(),left.end());
        trim(x);trim(y);
        add(x,hi);add(y,right);
        auto middle=multiply(x,y);
        subtract(middle,out);subtract(middle,top);
        add(out,middle,split);
        add(out,top,2*split);
        return out;
    }

    // Convert low + high * source^k. Reuse powers for all nodes at one
    // level. Small leaves use direct multiply-add without recursive setup.
    static Digits convert(View words,std::vector<Digits>& powers) {
        while (!words.empty() && !words.back()) words=words.first(words.size()-1);
        if (words.size()<=32) {
            Digits result;
            for (auto i=words.size();i>0;--i) {
                std::uint64_t carry=words[i-1];
                for (auto& digit:result) {
                    auto n=source*digit+carry;
                    digit=static_cast<std::uint32_t>(n%radix);
                    carry=n/radix;
                }
                while (carry) {
                    result.push_back(static_cast<std::uint32_t>(carry%radix));
                    carry/=radix;
                }
            }
            return result;
        }
        auto k=std::bit_floor(words.size()-1);
        auto index=static_cast<std::size_t>(std::countr_zero(k));
        if (powers.empty()) {
            Digits first;
            for (auto v=source;v;v/=radix) first.push_back(static_cast<std::uint32_t>(v%radix));
            powers.push_back(first);
        }
        while (powers.size()<=index) powers.push_back(multiply(powers.back(),powers.back()));
        auto upper=convert(words.subspan(k),powers);
        auto result=multiply(upper,powers[index]);
        add(result,convert(words.first(k),powers));
        return result;
    }
};
}

// Input has already passed lexical validation and has no separators.
inline std::vector<std::uint32_t> binary(std::string_view digits) {
    detail::Digits chunks;
    while (!digits.empty()) {
        auto part=digits.substr(digits.size()>9?digits.size()-9:0);
        std::uint32_t chunk=0;
        for (char c:part) chunk=chunk*10+static_cast<unsigned>(c-'0');
        chunks.push_back(chunk);
        digits.remove_suffix(part.size());
    }
    std::vector<detail::Digits> powers;
    return detail::Converter<detail::decimal_base,detail::binary_base>::convert(chunks,powers);
}

// Parse decimal text with an optional sign into a fixed-width bit pattern.
// 0 = success, 1 = invalid syntax, 2 = out of range. Syntax takes priority.
// The output is zero on failure (inactive payload in the native Result).
// Width is 1..64. Only the bit pattern is returned, with zero padding.
inline unsigned parse_word(std::string_view text,std::uint32_t width,bool signed_type,std::uint64_t& out) {
    out=0;
    const bool negative=text.starts_with('-');
    if (negative || text.starts_with('+')) text.remove_prefix(1);
    if (text.empty()) return 1;
    // More than 20 significant digits cannot fit even in UInt[64].
    // Check syntax without accumulating an out-of-range magnitude.
    if (text.size()>20) {
        auto first=text.find_first_not_of('0');
        if (first==text.npos) return 0;
        text.remove_prefix(first);
        if (text.size()>20) {
            for (char c:text) if (c<'0' || c>'9') return 1;
            return 2;
        }
    }
    std::uint64_t n=0;
    const auto* end=text.data()+text.size();
    auto result=std::from_chars(text.data(),end,n);
    // Even on overflow ptr points past the last matched digit.
    if (result.ptr!=end) return 1;
    if (result.ec!=std::errc{} || (negative && !signed_type && n)) return 2;
    const auto mask=UINT64_MAX>>(64-width);
    const auto limit=signed_type?(mask>>1)+negative:mask;
    if (n>limit) return 2;
    out=negative?(0-n)&mask:n;
    return 0;
}

// The native ABI expects little-endian bytes, including zero padding.
inline unsigned parse_fixed(std::string_view text,std::uint32_t width,bool signed_type,std::uint8_t* out) {
    auto count=(static_cast<std::size_t>(width)+7)/8;
    if (width && width<=64) {
        std::uint64_t n;
        auto code=parse_word(text,width,signed_type,n);
        for (std::size_t i=0;i<count;++i) out[i]=static_cast<std::uint8_t>(n>>(8*i));
        return code;
    }
    std::fill_n(out,count,0);
    bool negative=text.starts_with('-');
    if (negative || text.starts_with('+')) text.remove_prefix(1);
    if (text.empty()) return 1;
    auto first=text.find_first_not_of('0');
    if (first==text.npos) return 0;
    text.remove_prefix(first);
    for (char c:text) if (c<'0' || c>'9') return 1;
    if ((negative && !signed_type) || text.size()>width) return 2;
    const auto magnitude_bits=width-static_cast<unsigned>(signed_type);
    const auto words=binary(text);
    // A signed minimum is the sole allowed magnitude with an extra bit.
    auto bits=(words.size()-1)*32+std::bit_width(words.back());
    if (bits>magnitude_bits && (!negative || bits!=width || !std::has_single_bit(words.back()) ||
        std::any_of(words.begin(),words.end()-1,[](auto x){return x!=0;}))) return 2;
    unsigned carry=negative;
    for (std::size_t i=0;i<count;++i) {
        auto byte=i/4<words.size()?(words[i/4]>>(8*(i%4)))&255u:0u;
        auto value=negative?(255-byte)+carry:byte;
        out[i]=static_cast<std::uint8_t>(value);
        carry=value>>8;
    }
    if (width%8) out[count-1]&=(1u<<(width%8))-1;
    return 0;
}

inline std::string magnitude(const std::vector<std::uint32_t>& words,bool negative) {
    std::vector<detail::Digits> powers;
    auto chunks=detail::Converter<detail::binary_base,detail::decimal_base>::convert(words,powers);
    if (chunks.empty()) return "0";
    std::string result;
    result.reserve(chunks.size()*9+negative);
    if (negative) result.push_back('-');
    for (auto i=chunks.size();i>0;--i) {
        char digits[9];
        auto end=std::to_chars(digits,digits+sizeof digits,chunks[i-1]).ptr;
        if (i<chunks.size()) result.append(static_cast<std::size_t>(digits+sizeof digits-end),'0');
        result.append(digits,end);
    }
    return result;
}

// A zero-padded pattern of 1..64 bits. Negate in unsigned arithmetic
// before masking so the signed minimum never overflows.
inline std::string word(std::uint64_t value,std::uint32_t width,bool signed_type) {
    char text[21]; // optional sign and up to 20 decimal digits
    auto* digits=text;
    if (signed_type && (value>>(width-1))) {
        *digits++='-';
        value=(0-value) & (UINT64_MAX>>(64-width));
    }
    auto end=std::to_chars(digits,text+sizeof text,value).ptr;
    return {text,end};
}

// The input is an exact-width, little-endian bit pattern with zero high
// padding. Negate within that width to handle the signed minimum exactly.
inline std::string bits(const std::uint8_t* bytes,std::uint32_t width,bool signed_type) {
    if (width && width<=64) {
        std::uint64_t value=0;
        for (std::uint32_t i=0;i<(width+7)/8;++i)
            value|=static_cast<std::uint64_t>(bytes[i])<<(8*i);
        return word(value,width,signed_type);
    }
    std::vector<std::uint32_t> words((static_cast<std::size_t>(width)+31)/32);
    for (std::uint32_t i=0;i<(static_cast<std::size_t>(width)+7)/8;++i)
        words[i/4]|=static_cast<std::uint32_t>(bytes[i])<<(8*(i%4));
    bool negative=signed_type && ((bytes[(width-1)/8]>>((width-1)%8))&1);
    if (negative) {
        std::uint64_t carry=1;
        for (auto& word:words) {
            auto next=static_cast<std::uint64_t>(~word)+carry;
            word=static_cast<std::uint32_t>(next);
            carry=next>>32;
        }
        if (auto remainder=width%32) words.back()&=(std::uint32_t{1}<<remainder)-1;
    }
    return magnitude(words,negative);
}
}
