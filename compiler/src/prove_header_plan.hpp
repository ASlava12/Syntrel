#pragma once
#include "prove_header_pair.hpp"
#include "lang/frontend.hpp"
#include <set>

namespace lang {
// Only the prove command adds these private roots. Resolve the real generated
// calls in the declaring source's namespace, without touching its contents.
struct HeaderProof {
    std::vector<std::pair<std::string,std::string>> obligations;
    std::size_t bytes;
    Span site;
    std::size_t payloads;
    bool prefixed,direct;
    bool subtracts;
    bool raw_input;
    unsigned conditional;
    unsigned extensions;
    std::set<std::size_t> widths;
    std::optional<ChildRecord> child{};
    std::map<std::string,ChildCalls> calls{};
    unsigned groups=0;
    bool switched=false,prefix_integer=false,positioned=false;
    bool counted=false,rest=false,records=false,framed=false,utf8=false;
};

inline void emit_header_root(hir::Program& program,const Span& site,frontend::Limits limits,
                             const std::string& key,const std::string& params,
                             const std::string& result,const std::string& body) {
    auto source="function verify_header("+params+") -> "+result+":\n"+body;
    auto unit=frontend::parse(source,site.file,limits);
    auto& root=unit.functions.at(0);
    root.name=key;
    root.span=site;
    root.source_extent.reset();
    program.functions.push_back(std::move(root));
}
} // namespace lang
