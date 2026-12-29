#pragma once
#include "binary_bound.hpp"
#include "lang/frontend.hpp"

namespace lang {
// Only the prove command adds these private roots. Resolve the real generated
// calls in the declaring source's namespace, without touching its contents.
struct HeaderProof {
    std::vector<std::pair<std::string,std::string>> obligations;
    std::size_t bytes;
    Span site;
};

inline std::optional<HeaderProof> prepare_header_proof(hir::Program& program,const std::string& identity,
                                                       const std::string& name,frontend::Limits limits) {
    for (const auto& decl:program.structures) {
        if (decl.name!=identity || !decl.header_layout) continue;
        const auto& layout=*decl.header_layout;
        if (decl.fields.size()>16)
            throw Diagnostic("E_PROOF_UNKNOWN","not proved: expected at most 16 header fields",decl.span);
        std::string parameters,arguments,checks;
        std::size_t bits=layout.signature*8;
        for (std::size_t i=0;i<decl.fields.size();++i) {
            const auto& field=decl.fields[i];
            const auto& type=field.type;
            const auto& opt=layout.fields.at(i);
            if (!type.is_fixed_integer() || opt.extended || opt.uleb128 || opt.prefix_int ||
                opt.until || opt.length || opt.count || opt.rest || opt.when || opt.mask ||
                !opt.discriminator.empty())
                throw Diagnostic("E_PROOF_UNKNOWN","not proved: automatic header proof needs fixed integer fields",field.span);
            auto arg="field"+std::to_string(i);
            if (arg==name) arg+="_";
            if (i) {
                arguments+=", ";
                parameters+=", ";
            }
            arguments+=arg;
            parameters+=arg+": "+type.display();
            // Derive the expected positions from widths, independently of
            // the decoder. A mutually consistent field swap must still fail.
            if (bits%8==0 && type.bits%8==0) {
                checks+="    ensures result.read_"+std::string(opt.little?"le":"be")+
                    "_at::["+type.display()+"]("+std::to_string(bits/8)+").value_or(0) == "+arg+"\n";
            } else {
                if (type.is_signed() || type.bits>64)
                    throw Diagnostic("E_PROOF_UNKNOWN","not proved: unsupported packed field",field.span);
                for (unsigned j=0;j<type.bits;) {
                    auto pos=bits+j;
                    auto take=std::min<unsigned>(8-pos%8,type.bits-j);
                    auto mask=std::to_string((1u<<take)-1);
                    checks+="    ensures (((result["+std::to_string(pos/8)+"] >> "+
                        std::to_string(8-pos%8-take)+") & "+mask+") as UInt[64]) == ((("+arg+
                        " as UInt[64]) >> "+std::to_string(type.bits-j-take)+") & "+mask+")\n";
                    j+=take;
                }
            }
            bits+=type.bits;
        }
        if (layout.signature) {
            // The derive stores the decoded signature as an escaped Bytes literal.
            constexpr std::string_view prefix="magic ";
            const auto& magic=decl.binary_layout.at(1);
            if (!magic.starts_with(prefix))
                throw Diagnostic("E_PROOF_UNKNOWN","not proved: missing header signature",decl.span);
            checks+="    ensures result.starts_with("+magic.substr(prefix.size())+")\n";
        }
        const auto size=std::to_string(bits/8);
        const auto value=name+"("+arguments+")";
        HeaderProof proof{{},bits/8,decl.span};
        // Give each obligation its own ordinary proof budget. No obligation
        // assumes another one's result, including the output length.
        auto add=[&](std::string label,const std::string& postconditions) {
            const auto source="function verify_header("+parameters+") -> Bytes:\n"
                "    ensures result.byte_length() == "+size+"\n"+postconditions+
                "    return encode_"+name+"("+value+").value_or(b\"\")\n";
            auto probe=frontend::parse(source,decl.span.file,limits);
            auto& root=probe.functions.at(0);
            root.name="<prove:"+identity+":"+std::to_string(proof.obligations.size())+">";
            root.span=decl.span;
            root.source_extent.reset();
            proof.obligations.emplace_back(root.name,std::move(label));
            program.functions.push_back(std::move(root));
        };
        add("wire layout",checks);
        add("round trip","    ensures read_"+name+"(result) == Some(("+value+", "+size+"))\n");
        add("one-byte truncation","    ensures scan_"+name+"(result[:"+std::to_string(bits/8-1)+"]) == Ok(None)\n");
        add("trailing byte","    ensures scan_"+name+"(result + b\"!\") == Ok(Some(("+value+", "+size+")))\n");
        return proof;
    }
    return {};
}
} // namespace lang
