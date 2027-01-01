#pragma once
#include <string>
#include <string_view>

namespace lang {
inline bool sample_module_name(std::string_view module) {
    return !module.empty() && module.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.")==std::string_view::npos;
}

inline std::string sample_literal(std::string_view bytes) {
    std::string literal;
    constexpr char hex[]="0123456789abcdef";
    for (unsigned char byte:bytes) {
        literal+="\\x";
        literal+=hex[byte>>4];
        literal+=hex[byte&15];
    }
    return literal;
}
}
