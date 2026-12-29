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
    bool payload;
};

inline std::optional<HeaderProof> prepare_header_proof(hir::Program& program,const std::string& identity,
                                                       const std::string& name,frontend::Limits limits) {
    for (const auto& decl:program.structures) {
        if (decl.name!=identity || !decl.header_layout) continue;
        std::string parameters,checks,payload,length;
        std::size_t bits=0,inputs=0;
        std::map<std::string,std::string> sizes;
        auto construct=[&](auto& self,const hir::StructureDefinition& record,const std::string& path,
                           unsigned depth)->std::string {
            const auto& layout=*record.header_layout;
            if (layout.signature) {
                constexpr std::string_view prefix="magic ";
                const auto& magic=record.binary_layout.at(1);
                if (!magic.starts_with(prefix))
                    throw Diagnostic("E_PROOF_UNKNOWN","not proved: missing header signature",record.span);
                auto start=bits/8;
                bits+=layout.signature*8;
                checks+="    ensures result["+std::to_string(start)+":"+std::to_string(bits/8)+"] == "+
                        magic.substr(prefix.size())+"\n";
            }
            std::string arguments;
            for (std::size_t i=0;i<record.fields.size();++i) {
                const auto& field=record.fields[i];
                const auto& type=field.type;
                const auto& opt=layout.fields.at(i);
                auto unsupported=[&] {
                    return Diagnostic("E_PROOF_UNKNOWN","not proved: expected fixed integer fields, local headers or a final directly sized Bytes field",field.span);
                };
                if (opt.extended || opt.uleb128 || opt.prefix_int || opt.until || opt.count ||
                    opt.rest || opt.when || opt.mask || !opt.discriminator.empty()) throw unsupported();
                if (i) arguments+=", ";
                if (type.kind==TypeKind::Named && !opt.length) {
                    if (depth>=16 || bits%8 || !type.type_arguments.empty()) throw unsupported();
                    auto key=program.namespaces?program.namespaces->lookup(type.nominal,field.span):type.nominal;
                    auto nested=std::find_if(program.structures.begin(),program.structures.end(),
                        [&](const auto& item){return item.name==key;});
                    if (nested==program.structures.end() || !nested->header_layout ||
                        nested->span.file!=decl.span.file) throw unsupported();
                    arguments+=type.nominal+"("+self(self,*nested,path+field.name+".",depth+1)+")";
                    continue;
                }
                if (inputs>=16)
                    throw Diagnostic("E_PROOF_UNKNOWN","not proved: expected at most 16 header fields",field.span);
                auto arg="field"+std::to_string(inputs++);
                while (arg==name || std::any_of(program.structures.begin(),program.structures.end(),
                       [&](const auto& item){return item.name==arg || item.name.ends_with("::"+arg);})) arg+="_";
                if (!parameters.empty()) parameters+=", ";
                arguments+=arg;
                parameters+=arg+": "+type.display();
                if (type.kind==TypeKind::Bytes) {
                    const auto& n=opt.length;
                    auto source=sizes.find(n.source);
                    if (depth || i+1!=record.fields.size() || bits%8 || n.bits || n.scale!=1 ||
                        n.offset || !n.other.empty() || source==sizes.end()) throw unsupported();
                    length="("+source->second+" as UInt[64])";
                    payload=arg;
                    checks+="    ensures result["+std::to_string(bits/8)+":] == "+payload+"\n";
                    continue;
                }
                if (!type.is_fixed_integer() || opt.length) throw unsupported();
                if (type.kind==TypeKind::Unsigned && type.bits<=64) sizes[path+field.name]=arg;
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
            return arguments;
        };
        const auto value=name+"("+construct(construct,decl,"",0)+")";
        if (!bits || bits%8)
            throw Diagnostic("E_PROOF_UNKNOWN","not proved: expected whole header bytes",decl.span);
        const auto body=payload+".byte_length()";
        const auto size=std::to_string(bits/8)+(payload.empty()?"":" + "+body);
        const auto encode="encode_"+name+"("+value+")";
        HeaderProof proof{{},bits/8,decl.span,!payload.empty()};
        auto root_for=[&](std::string label,const std::string& clauses) {
            const auto source="function verify_header("+parameters+") -> Bytes:\n"+clauses;
            auto probe=frontend::parse(source,decl.span.file,limits);
            auto& root=probe.functions.at(0);
            root.name="<prove:"+identity+":"+std::to_string(proof.obligations.size())+">";
            root.span=decl.span;
            root.source_extent.reset();
            proof.obligations.emplace_back(root.name,std::move(label));
            program.functions.push_back(std::move(root));
        };
        // Each obligation checks its own output length under the same input contract.
        auto add=[&](std::string label,const std::string& postconditions,std::string extra="") {
            std::string requires_size=payload.empty()?"":"    requires "+length+" == "+body+"\n";
            root_for(label,requires_size+extra+"    ensures result.byte_length() == "+size+"\n"+
                     postconditions+"    return "+encode+".value_or(b\"\")\n");
        };
        add("wire layout",checks);
        add("round trip","    ensures read_"+name+"(result) == Some(("+value+", "+size+"))\n");
        add("one-byte truncation","    ensures scan_"+name+"(result[:"+std::to_string(bits/8-1)+"]) == Ok(None)\n");
        add("trailing byte","    ensures scan_"+name+"(result + b\"!\") == Ok(Some(("+value+", "+size+")))\n");
        if (!payload.empty()) {
            add("payload truncation","    ensures scan_"+name+"(result[:result.byte_length()-1]) == Ok(None)\n",
                "    requires "+body+" > 0\n");
            // With an empty body the budget runs out inside the fixed prefix.
            auto budget="    ensures scan_"+name+"(result, 0, result.byte_length()-1) == Err("+name+"ReadError.TooLarge)\n";
            add("header budget",budget,"    requires "+body+" == 0\n");
            add("payload budget",budget,"    requires "+body+" > 0\n");
            root_for("length mismatch","    requires "+length+" != "+body+"\n    ensures "+encode+
                     " == None\n    return b\"\"\n");
        }
        return proof;
    }
    return {};
}
} // namespace lang
