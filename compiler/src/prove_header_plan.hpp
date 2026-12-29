#pragma once
#include "prove_header_pair.hpp"
#include "lang/frontend.hpp"
#include <set>

namespace lang {
// Only the prove command adds these private roots. Resolve the real generated
// calls in the declaring source's namespace, without touching its contents.
struct RecordFold {std::string parent,item,prefix; std::optional<unsigned> marker{};};
// Only obligations about a single field carry its path. Whole-record
// checks retain the declaring type's location even after composition.
struct HeaderOrigin {
    std::string path;
    Span site;
    Diagnostic unknown(const std::string& reason,std::vector<RelatedSpan> notes={}) const {
        return Diagnostic("E_PROOF_UNKNOWN","not proved: "+path+": "+reason,site,std::move(notes));
    }
};
struct HeaderObligation {
    std::string target,label;
    HeaderOrigin origin;
    Diagnostic failure(const Diagnostic& error) const {
        auto prefix=origin.path.empty()?std::string{}:origin.path+": ";
        return Diagnostic(error.code,prefix+label+": "+error.what(),origin.site);
    }
};
struct HeaderProof {
    std::vector<HeaderObligation> obligations;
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
    std::size_t list_count=0;
    unsigned groups=0;
    bool switched=false,nested_switch=false,prefix_integer=false,positioned=false;
    std::optional<RecordFold> fold{};
    bool bounded_records=false,list_tail=false,counted=false,counted_rows=false,rest=false,records=false,framed=false,utf8=false;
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
inline std::string header_integer(const Type& type,const hir::HeaderField& opt,const hir::FieldDefinition& field,
                                  std::size_t bits,const std::string& arg,const std::string& input,std::string& checks,
                                  const auto& position,const auto& raw_position,const auto& field_end) {
    std::string read;
    // Derive the expected positions from widths, independently of
    // the decoder. A mutually consistent field swap must still fail.
    if (bits%8==0 && type.bits%8==0) {
        auto method=".read_"+std::string(opt.little?"le":"be")+
            "_at::["+type.display()+"](";
        checks+="    ensures result"+method+position(bits/8)+").value_or(0) == "+arg+"\n";
        read=input+method+raw_position(bits/8)+").value_or(0)";
        field_end((bits+type.bits)/8);
    } else {
        std::string packed;
        if (type.is_signed() || type.bits>64)
            throw Diagnostic("E_PROOF_UNKNOWN","not proved: unsupported packed field",field.span);
        for (unsigned j=0;j<type.bits;) {
            auto pos=bits+j;
            auto take=std::min<unsigned>(8-pos%8,type.bits-j);
            auto mask=std::to_string((1u<<take)-1);
            checks+="    ensures (((result["+position(pos/8)+"] >> "+
                std::to_string(8-pos%8-take)+") & "+mask+") as UInt[64]) == ((("+arg+
                " as UInt[64]) >> "+std::to_string(type.bits-j-take)+") & "+mask+")\n";
            // Reconstruct from the input at absolute bit offsets, without
            // invoking the encoder or assuming the decoded field value.
            if (pos%8==0) field_end(pos/8+1);
            if (!packed.empty()) packed+=" | ";
            packed+="(((("+input+"["+raw_position(pos/8)+"] >> "+
                std::to_string(8-pos%8-take)+") & "+mask+") as UInt[64]) << "+
                std::to_string(type.bits-j-take)+")";
            j+=take;
        }
        read="("+packed+").try_as::["+type.display()+"]().ok().value_or(0)";
    }
    return read;
}
} // namespace lang
