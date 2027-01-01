#pragma once
#include "standard_sources.hpp"
#include "lang/frontend.hpp"
#include "lang/utf8.hpp"
#include <llvm/Support/Unicode.h>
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

struct Recipe {
    std::string_view name,words,body;
};

inline constexpr Recipe recipes[] = {
#include "recipes.inc"
};

inline std::string fold(std::string_view text) {
    if (!utf8::valid(text)) throw Diagnostic("E_ARGUMENT","invalid UTF-8 search term");
    std::string result;
    result.reserve(text.size());
    for (std::size_t i=0;i<text.size();i+=utf8::width(text,i))
        utf8::append_scalar(result,llvm::sys::unicode::foldCharSimple(utf8::decode_scalar(text,i)));
    return result;
}

inline bool matches(const std::vector<std::string>& terms,std::string_view key) {
    for (const auto& term:terms)
        if (key.find(term)==std::string::npos) return false;
    return true;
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
    auto emit=[&](const std::string& owner,const auto& group) {
        const auto type=owner.substr(0,owner.find('['));
        if (exports && !exports->contains(type)) return;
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
    };
    auto contract=program.interfaces.begin();
    auto emit_contract=[&](const auto& decl) {
        auto owner=decl.name;
        for (const auto& param:decl.generic_parameters)
            owner+=(owner==decl.name?"[":", ")+param.name;
        if (!decl.generic_parameters.empty()) owner+="]";
        emit(owner,decl);
    };
    for (const auto& group:program.method_groups) {
        while (contract!=program.interfaces.end() && contract->span.begin<group.span.begin)
            emit_contract(*contract++);
        emit(group.target.display(),group);
    }
    while (contract!=program.interfaces.end()) emit_contract(*contract++);
}

// Only the CLI's embedded sources and validated SDK examples are consulted.
struct Match {
    std::string kind,name,use,declaration,note;
    const Recipe* recipe;
    bool selected;
};
inline void find(std::ostream& out,const std::vector<std::string>& terms,bool tsv,bool example,
                 std::vector<Match>* catalog=nullptr) {
    std::vector<const Recipe*> candidates;
    auto show=[&](std::string_view kind,const std::string& name,const std::string& use,
                  const std::string& declaration,const std::string& note) {
        // An unsupported feature in the last column must not advertise a profile.
        const Recipe* recipe=nullptr;
        for (const auto& item:recipes)
            if (item.name==name) { recipe=&item; break; }
        if (example && !recipe) return;
        auto key=name+" "+use+" "+declaration+(kind!="profile"?" "+note:"");
        if (recipe) key+=" "+std::string(recipe->words);
        const bool selected=terms.empty() || matches(terms,fold(key));
        if (catalog) {
            catalog->push_back({std::string(kind),name,use,declaration,note,recipe,selected});
            return;
        }
        if (!selected) return;
        if (example) {
            candidates.push_back(recipe);
            return;
        }
        if (tsv) {
            out<<kind<<'\t'<<name<<'\t'<<use<<'\t'<<declaration<<'\t'<<note
               <<(recipe?" [example]":"")<<'\n';
        } else {
            out<<kind<<"  "<<name<<"\n";
            if (!use.empty()) out<<"  "<<use<<"\n";
            out<<"  "<<declaration<<"\n";
            if (recipe) out<<"  syntrel find --example "<<name<<"\n";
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
    if (example) {
        // Prefer a complete symbol over other substring matches (sorted vs sorted_by).
        if (terms.size()==1) {
            const Recipe* exact=nullptr;
            for (auto item:candidates) {
                if (fold(item->name)==terms.front()) { out<<item->body; return; }
                if (fold(item->name.substr(item->name.rfind('.')+1))==terms.front()) {
                    if (exact) { exact=nullptr; break; }
                    exact=item;
                }
            }
            if (exact) { out<<exact->body; return; }
        }
        if (candidates.empty()) throw Diagnostic("E_ARGUMENT","no matching example");
        // A task phrase is more specific than separate substring hits
        // in a signature (e.g. "group by key" vs group_by_bounded).
        if (candidates.size()>1 && terms.size()>1) {
            std::string phrase=" ";
            for (const auto& term:terms) phrase+=term+" ";
            const Recipe* exact=nullptr;
            for (auto item:candidates) {
                if ((" "+fold(item->words)+" ").find(phrase)==std::string::npos) continue;
                if (exact) { exact=nullptr; break; }
                exact=item;
            }
            if (exact) { out<<exact->body; return; }
        }
        if (candidates.size()>1) {
            std::string message="ambiguous example, specify one of";
            for (auto item:candidates) message+=" "+std::string(item->name);
            throw Diagnostic("E_ARGUMENT",message);
        }
        out<<candidates.front()->body;
        return;
    }
    for (auto p:profiles)
        show("profile",std::string(p.name),std::string(p.path),std::string(p.scope),std::string(p.limitations));
}
} // namespace lang::catalog
