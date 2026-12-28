#pragma once
#include <cstdint>
#include <cstring>
#include <cstddef>
#include <string_view>
#include <optional>
#include <string>

namespace lang::utf8 {
inline bool scalar(std::uint32_t value) {
    return value<=0x10ffff && !(value>=0xd800 && value<=0xdfff);
}
// RFC 3629 scalar encoding: reject overlong sequences, surrogates,
// out-of-domain leading bytes, invalid continuations and truncation.
struct Scan {
    std::size_t scalars{};
    std::optional<std::size_t> error;
    // Nonzero only when the tail is a prefix of a valid scalar. Whole
    // values still report truncation at the first byte of that scalar.
    unsigned missing{};
};
inline Scan scan(std::string_view text) {
    // Two possibly overlapping loads cover the whole short string.
    if (text.size()>=8 && text.size()<=16) {
        std::uint64_t first,last;
        std::memcpy(&first,text.data(),sizeof(first));
        std::memcpy(&last,text.data()+text.size()-sizeof(last),sizeof(last));
        if (!((first|last) & UINT64_C(0x8080808080808080))) return {text.size(),{}};
    }
    std::size_t count=0;
    for (std::size_t i=0;i<text.size();) {
        auto start=i;
        auto c=static_cast<unsigned char>(text[i++]);
        if (c<0x80) {
            // Each ASCII byte is exactly one scalar, including NUL. Read only
            // complete words. memcpy also handles unaligned input on all targets.
            while (text.size()-i>=sizeof(std::uint64_t)) {
                std::uint64_t word;
                std::memcpy(&word,text.data()+i,sizeof(word));
                if (word & UINT64_C(0x8080808080808080)) break;
                i+=sizeof(word);
                // Only try wider loads once a full ASCII word has matched.
                // On a mixed block, resume at the same offset with one word.
                std::uint64_t words[4];
                while (text.size()-i>=sizeof(words)) {
                    std::memcpy(words,text.data()+i,sizeof(words));
                    if ((words[0]|words[1]|words[2]|words[3]) & UINT64_C(0x8080808080808080)) break;
                    i+=sizeof(words);
                }
            }
            count+=i-start;
            continue;
        }
        // Lead and first continuation bounds below exclude overlong forms,
        // surrogate code points and values above U+10FFFF without decoding.
        if (c<0xc2 || c>0xf4) return {count,start};
        if (c<0xe0) {
            if (i==text.size()) return {count,start,1};
            if ((text[i++]&0xc0)!=0x80) return {count,start};
            ++count;
            continue;
        }
        if (c<0xf0) {
            if (i==text.size()) return {count,start,2};
            auto second=static_cast<unsigned char>(text[i++]);
            if ((second&0xc0)!=0x80 || (c==0xe0 && second<0xa0) || (c==0xed && second>0x9f))
                return {count,start};
            if (i==text.size()) return {count,start,1};
            if ((text[i++]&0xc0)!=0x80) return {count,start};
            ++count;
            continue;
        }
        constexpr unsigned n=3;
        for (unsigned j=0;j<n;++j) {
            if (i==text.size()) return {count,start,n-j};
            auto next=static_cast<unsigned char>(text[i++]);
            if (!j && ((c==0xf0 && next<0x90) || (c==0xf4 && next>0x8f))) return {count,start};
            if ((next&0xc0)!=0x80) return {count,start};
        }
        ++count;
    }
    return {count,{}};
}
inline std::optional<std::size_t> scalar_count(std::string_view text) {
    auto result=scan(text);
    if (result.error) return {};
    return result.scalars;
}
inline bool valid(std::string_view text) { return !scan(text).error; }
// The following operations consume already-validated UTF-8.
inline unsigned width(std::string_view text,std::size_t offset) {
    auto c=static_cast<unsigned char>(text[offset]);
    return c<0x80?1:c<0xe0?2:c<0xf0?3:4;
}
inline std::uint32_t decode_scalar(std::string_view text,std::size_t offset) {
    auto n=width(text,offset);
    auto c=static_cast<unsigned char>(text[offset]);
    std::uint32_t result=n==1?c:n==2?c&31:n==3?c&15:c&7;
    for (unsigned i=1;i<n;++i) result=(result<<6)|(static_cast<unsigned char>(text[offset+i])&63);
    return result;
}
inline std::size_t previous(std::string_view text,std::size_t offset) {
    do {--offset;} while (offset && (static_cast<unsigned char>(text[offset])&0xc0)==0x80);
    return offset;
}
inline bool forbidden_source_scalar(std::uint32_t c) {
    return (c<32 && c!='\n' && c!='\r' && c!='\t') || (c>=0x7f && c<=0x9f) ||
        c==0xfeff || c==0x2028 || c==0x2029 || c==0x061c || c==0x200e || c==0x200f ||
        (c>=0x202a && c<=0x202e) || (c>=0x2066 && c<=0x2069);
}
inline void append_scalar(std::string& out,std::uint32_t v) {
    // The caller proves scalar(v).
    if (v<0x80) out.push_back(static_cast<char>(v));
    else if (v<0x800) {
        out.push_back(static_cast<char>(0xc0|(v>>6)));
        out.push_back(static_cast<char>(0x80|(v&63)));
    } else if (v<0x10000) {
        out.push_back(static_cast<char>(0xe0|(v>>12)));
        out.push_back(static_cast<char>(0x80|((v>>6)&63)));
        out.push_back(static_cast<char>(0x80|(v&63)));
    } else {
        out.push_back(static_cast<char>(0xf0|(v>>18)));
        out.push_back(static_cast<char>(0x80|((v>>12)&63)));
        out.push_back(static_cast<char>(0x80|((v>>6)&63)));
        out.push_back(static_cast<char>(0x80|(v&63)));
    }
}
}
