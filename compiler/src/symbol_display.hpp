#pragma once
#include <string>
#include <string_view>

namespace lang {
// HIR encodes module dots as "::". Restore the spelling of the package
// and version in diagnostics without changing linkage or nominal equality.
inline std::string display_symbol(std::string_view symbol) {
    std::string text;
    while (true) {
        const auto at=symbol.find('@');
        if (at==symbol.npos) break;
        const auto slash=symbol.find('/',at);
        if (slash==symbol.npos) break;
        if (at==0) break;
        auto first=symbol.find_last_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:",at-1);
        first=first==symbol.npos?0:first+1;
        text+=symbol.substr(0,first);
        auto prefix=symbol.substr(first,slash-first);
        for (auto pos=prefix.find("::");pos!=prefix.npos;pos=prefix.find("::")) {
            text+=prefix.substr(0,pos);
            text+='.';
            prefix.remove_prefix(pos+2);
        }
        text+=prefix;
        symbol.remove_prefix(slash);
    }
    text+=symbol;
    // Show enough of a compact specialization to distinguish adjacent
    // session entries. Linkage and cache lookups always use the full key.
    if (auto at=text.find("::[#");at!=std::string::npos && text.find(']',at)==at+4+64)
        text.replace(at+4+12,64-12,"…");
    return text;
}
}
