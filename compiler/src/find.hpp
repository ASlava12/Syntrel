#pragma once
#include "standard_sources.hpp"
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

namespace lang::catalog {
struct Profile {
    std::string_view name, path, scope, limitations;
};

inline constexpr Profile profiles[] = {
#include "protocol_profiles.inc"
};

inline std::string fold(std::string text) {
    for (auto& ch:text)
        if (ch>='A' && ch<='Z') ch=char(ch-'A'+'a');
    return text;
}

// Only the CLI's embedded sources and validated SDK examples are consulted.
inline void find(std::ostream& out,const std::vector<std::string>& terms,bool tsv) {
    auto show=[&](std::string_view kind,const std::string& name,const std::string& use,
                  const std::string& declaration,const std::string& note) {
        // An unsupported feature in the last column must not advertise a profile.
        const auto key=fold(name+" "+use+" "+declaration+(kind=="std"?" "+note:""));
        for (const auto& term:terms)
            if (key.find(term)==std::string::npos) return;
        if (tsv) {
            out<<kind<<'\t'<<name<<'\t'<<use<<'\t'<<declaration<<'\t'<<note<<'\n';
        } else {
            out<<kind<<"  "<<name<<"\n  "<<use<<"\n  "<<declaration<<"\n";
            if (!note.empty()) out<<"  "<<(kind=="profile"?"Outside scope: ":"")<<note<<"\n";
        }
    };
    for (auto [module,source]:standard_sources) {
        std::istringstream input{std::string(source)};
        std::string note,attributes,line;
        while (std::getline(input,line)) {
            if (line.starts_with("## ")) {
                if (!note.empty()) note+=' ';
                note+=line.substr(3);
                continue;
            }
            if (line.starts_with('@')) {
                attributes+=line+" ";
                continue;
            }
            if (line.starts_with("public ")) {
                const auto start=line.find(' ',7)+1;
                const auto symbol=line.substr(start,line.find_first_of("[(: ",start)-start);
                if (line.ends_with(':')) line.pop_back();
                show("std",std::string(module)+"."+symbol,
                     "from "+std::string(module)+" import "+symbol,attributes+line.substr(7),note);
            }
            note.clear();
            attributes.clear();
        }
    }
    for (auto p:profiles)
        show("profile",std::string(p.name),std::string(p.path),std::string(p.scope),std::string(p.limitations));
}
} // namespace lang::catalog
