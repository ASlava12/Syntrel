#pragma once
#include "standard_sources.hpp"
#include "lang/frontend.hpp"
#include <ostream>
#include <set>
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

// Keep descriptions in a single TSV field even for wrapped contracts.
inline std::string single_line(std::string text) {
    for (auto& ch:text)
        if (ch=='\t' || ch=='\n' || ch=='\r') ch=' ';
    return text;
}

inline void methods(std::string_view module,std::string_view source,const hir::Program& program,
                    const std::set<std::string>* exports,const auto& show) {
    const auto signatures=frontend::method_signatures(source,program);
    for (const auto& group:program.method_groups) {
        const auto owner=group.target.display();
        const auto type=owner.substr(0,owner.find('['));
        if (exports && !exports->contains(type)) continue;
        const auto use=exports?"from "+std::string(module)+" import "+type:"";
        for (const auto& method:group.methods) {
            const bool receiver=!method.parameters.empty() && method.parameters.front().name=="self";
            if (!receiver && !method.explicitly_public) continue;
            auto signature=signatures.at(method.span.begin);
            auto docs=frontend::documentation(source,method.span.begin);
            if (signature.ends_with(':')) signature.pop_back();
            show(exports?(receiver?"method":"associated"):"core",
                 std::string(module)+"."+type+"."+method.name,use,
                 owner+"  "+single_line(signature),single_line(docs));
        }
    }
}

// Only the CLI's embedded sources and validated SDK examples are consulted.
inline void find(std::ostream& out,const std::vector<std::string>& terms,bool tsv) {
    auto show=[&](std::string_view kind,const std::string& name,const std::string& use,
                  const std::string& declaration,const std::string& note) {
        // An unsupported feature in the last column must not advertise a profile.
        const auto key=fold(name+" "+use+" "+declaration+(kind!="profile"?" "+note:""));
        for (const auto& term:terms)
            if (key.find(term)==std::string::npos) return;
        if (tsv) {
            out<<kind<<'\t'<<name<<'\t'<<use<<'\t'<<declaration<<'\t'<<note<<'\n';
        } else {
            out<<kind<<"  "<<name<<"\n";
            if (!use.empty()) out<<"  "<<use<<"\n";
            out<<"  "<<declaration<<"\n";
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
        const auto unit=frontend::parse_source_unit(source,std::string(module),frontend::local_input);
        methods(module,source,unit.program,&unit.exported,show);
    }
    methods("core",hir::core_methods_source(),hir::core_methods_program(),nullptr,show);
    for (auto p:profiles)
        show("profile",std::string(p.name),std::string(p.path),std::string(p.scope),std::string(p.limitations));
}
} // namespace lang::catalog
