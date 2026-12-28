#pragma once
#include "lang/utf8.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace lang::json_string {
struct Token {
    std::size_t next;
    std::size_t bytes;
    // Every escape consumes more bytes than its UTF-8 output.
    bool verbatim(std::size_t start) const { return next-start-2==bytes; }
};

inline bool quad(std::string_view input,std::size_t& pos,std::uint32_t& value) {
    if (input.size()-pos<4) return false;
    value=0;
    for (unsigned j=0;j<4;++j) {
        auto c=input[pos++];
        value<<=4;
        if (c>='0' && c<='9') value+=c-'0';
        else if (c>='a' && c<='f') value+=c-'a'+10;
        else if (c>='A' && c<='F') value+=c-'A'+10;
        else return false;
    }
    return true;
}

// The first pass validates the token and measures its UTF-8 payload. Repeat
// with an output only after checking both per-value and live memory limits.
inline std::optional<Token> read(std::string_view input,std::uint64_t start,std::string* out=nullptr) {
    if (start>=input.size() || input[start]!='"') return {};
    std::size_t i=static_cast<std::size_t>(start)+1,bytes=0;
    while (i<input.size()) {
        auto first=i;
        while (i<input.size() && static_cast<unsigned char>(input[i])>=32 && input[i]!='"' && input[i]!='\\') ++i;
        if (i==input.size()) return {};
        auto raw=input.substr(first,i-first);
        if (!raw.empty()) {
            if (!utf8::valid(raw)) return {};
            bytes+=raw.size();
            if (out) out->append(raw);
        }
        if (input[i]=='"') return Token{i+1,bytes};
        if (input[i++]!='\\' || i==input.size()) return {};
        std::uint32_t code=static_cast<unsigned char>(input[i++]);
        switch (code) {
        case '"': case '\\': case '/': break;
        case 'b': code=8;break;
        case 'f': code=12;break;
        case 'n': code=10;break;
        case 'r': code=13;break;
        case 't': code=9;break;
        case 'u':
            if (!quad(input,i,code)) return {};
            if (code>=0xd800 && code<=0xdbff) {
                if (input.substr(i,2)!="\\u") return {};
                i+=2;
                std::uint32_t low;
                if (!quad(input,i,low) || low<0xdc00 || low>0xdfff) return {};
                code=0x10000+((code-0xd800)<<10)+(low-0xdc00);
            } else if (!utf8::scalar(code)) return {};
            break;
        default: return {};
        }
        bytes+=code<0x80?1:code<0x800?2:code<0x10000?3:4;
        if (out) utf8::append_scalar(*out,code);
    }
    return {};
}

// Text is already valid UTF-8. Keep the existing wire format, including
// lowercase four-digit escapes for every control byte.
inline std::size_t quote(std::string_view text,std::string* out=nullptr) {
    constexpr char hex[]="0123456789abcdef";
    std::size_t bytes=2,first=0;
    if (out) out->push_back('"');
    for (std::size_t i=0;i<text.size();++i) {
        auto c=static_cast<unsigned char>(text[i]);
        if (c>=32 && c!='"' && c!='\\') continue;
        bytes+=i-first+(c<32?6:2);
        if (out) {
            out->append(text.substr(first,i-first));
            out->push_back('\\');
            if (c<32) {
                out->append("u00");
                out->push_back(hex[c>>4]);
                out->push_back(hex[c&15]);
            } else out->push_back(static_cast<char>(c));
        }
        first=i+1;
    }
    if (out) {
        out->append(text.substr(first));
        out->push_back('"');
    }
    return bytes+text.size()-first;
}
}
