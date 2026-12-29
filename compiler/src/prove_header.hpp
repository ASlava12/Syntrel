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
    bool prefixed;
    bool subtracts;
    bool raw_input;
};

inline std::optional<HeaderProof> prepare_header_proof(hir::Program& program,const std::string& identity,
                                                       const std::string& name,frontend::Limits limits) {
    for (const auto& decl:program.structures) {
        if (decl.name!=identity || !decl.header_layout) continue;
        std::string parameters,checks,payload,length;
        std::size_t bits=0,inputs=0,body_at=0;
        bool prefixed=false,raw_layout=true;
        std::string minimum,declared,raw_declared,raw_length;
        struct SizeField { std::string argument,read; unsigned width; };
        auto fresh=[&](std::string arg) {
            while (arg==name || std::any_of(program.structures.begin(),program.structures.end(),
                   [&](const auto& item){return item.name==arg || item.name.ends_with("::"+arg);})) arg+="_";
            return arg;
        };
        const auto input=fresh("raw");
        std::vector<std::size_t> field_ends;
        std::map<std::size_t,std::string> signatures;
        std::optional<std::size_t> sign_byte;
        auto position=[&](std::size_t byte) {
            return std::to_string(byte)+(payload.empty()?"":" + "+payload+".byte_length()");
        };
        auto raw_position=[&](std::size_t byte) {
            return std::to_string(byte)+(payload.empty()?"":" + "+raw_length);
        };
        std::map<std::string,SizeField> sizes;
        auto construct=[&](auto& self,const hir::StructureDefinition& record,const std::string& path,
                           unsigned depth)->std::pair<std::string,std::string> {
            const auto& layout=*record.header_layout;
            if (layout.signature) {
                constexpr std::string_view prefix="magic ";
                const auto& magic=record.binary_layout.at(1);
                if (!magic.starts_with(prefix))
                    throw Diagnostic("E_PROOF_UNKNOWN","not proved: missing header signature",record.span);
                auto start=bits/8;
                bits+=layout.signature*8;
                field_ends.push_back(bits/8);
                signatures.emplace(bits/8,magic.substr(prefix.size()));
                checks+="    ensures result["+std::to_string(start)+":"+std::to_string(bits/8)+"] == "+
                        magic.substr(prefix.size())+"\n";
            }
            std::string arguments,raw_arguments;
            for (std::size_t i=0;i<record.fields.size();++i) {
                const auto& field=record.fields[i];
                const auto& type=field.type;
                const auto& opt=layout.fields.at(i);
                auto unsupported=[&] {
                    return Diagnostic("E_PROOF_UNKNOWN","not proved: expected fixed integer fields, local headers or one sized Bytes field",field.span);
                };
                if (opt.extended || opt.uleb128 || opt.prefix_int || opt.until || opt.count ||
                    opt.rest || opt.when || opt.mask || !opt.discriminator.empty()) throw unsupported();
                if (i) { arguments+=", "; raw_arguments+=", "; }
                if (type.kind==TypeKind::Named && !opt.length) {
                    if (!payload.empty() || depth>=16 || bits%8 || !type.type_arguments.empty()) throw unsupported();
                    auto key=program.namespaces?program.namespaces->lookup(type.nominal,field.span):type.nominal;
                    auto nested=std::find_if(program.structures.begin(),program.structures.end(),
                        [&](const auto& item){return item.name==key;});
                    if (nested==program.structures.end() || !nested->header_layout ||
                        nested->span.file!=decl.span.file) throw unsupported();
                    auto [args,raw]=self(self,*nested,path+field.name+".",depth+1);
                    arguments+=type.nominal+"("+args+")";
                    raw_arguments+=type.nominal+"("+raw+")";
                    continue;
                }
                if (inputs>=16)
                    throw Diagnostic("E_PROOF_UNKNOWN","not proved: expected at most 16 header fields",field.span);
                auto arg=fresh("field"+std::to_string(inputs++));
                if (!parameters.empty()) parameters+=", ";
                arguments+=arg;
                parameters+=arg+": "+type.display();
                if (type.kind==TypeKind::Bytes) {
                    const auto& n=opt.length;
                    if (depth || !payload.empty() || bits%8 || n.scale!=1 || (n.offset && !n.subtract) ||
                        !n.other.empty()) throw unsupported();
                    if (n.bits) {
                        // Only widths with a representable maximum and a reachable
                        // oversized input can use the two complementary contracts.
                        if (n.bits>=64)
                            throw Diagnostic("E_PROOF_UNKNOWN","not proved: automatic length prefix needs UInt[8], UInt[16] or UInt[32]",field.span);
                        prefixed=true;
                        length=std::to_string((std::uint64_t{1}<<n.bits)-1);
                        checks+="    ensures (result.read_"+std::string(opt.little?"le":"be")+
                            "_at::[UInt["+std::to_string(n.bits)+"]]("+position(bits/8)+
                            ").value_or(0) as UInt[64]) == "+arg+".byte_length()\n";
                        raw_declared="("+input+".read_"+std::string(opt.little?"le":"be")+
                            "_at::[UInt["+std::to_string(n.bits)+"]]("+position(bits/8)+
                            ").value_or(0) as UInt[64])";
                        bits+=n.bits;
                        field_ends.push_back(bits/8);
                    } else {
                        auto source=sizes.find(n.source);
                        if (source==sizes.end()) throw unsupported();
                        const auto& field_size=source->second;
                        length="("+field_size.argument+" as UInt[64])";
                        if (field_size.width>32) raw_layout=false;
                        raw_declared="("+field_size.read+" as UInt[64])";
                        if (n.offset) {
                            // A valid empty and a valid nonempty payload must both exist.
                            // The raw decoder proof needs a directly readable length
                            // and enough headroom to add the header in UInt[64].
                            if (!raw_layout || field_size.width>32 || i+1!=record.fields.size() ||
                                n.offset>=((std::uint64_t{1}<<field_size.width)-1)) throw unsupported();
                            declared=length;
                            minimum=std::to_string(n.offset);
                            length+=" - "+minimum;
                        }
                    }
                    body_at=bits/8;
                    raw_length=minimum.empty()?raw_declared:"("+raw_declared+" - "+minimum+")";
                    raw_arguments+=input+"["+std::to_string(body_at)+":"+std::to_string(body_at)+" + "+raw_length+"]";
                    payload=arg;
                    checks+="    ensures result["+std::to_string(body_at)+":"+position(body_at)+"] == "+payload+"\n";
                    continue;
                }
                if (!type.is_fixed_integer() || opt.length) throw unsupported();
                std::string read;
                // Derive the expected positions from widths, independently of
                // the decoder. A mutually consistent field swap must still fail.
                if (bits%8==0 && type.bits%8==0) {
                    auto method=".read_"+std::string(opt.little?"le":"be")+
                        "_at::["+type.display()+"](";
                    checks+="    ensures result"+method+position(bits/8)+").value_or(0) == "+arg+"\n";
                    read=input+method+raw_position(bits/8)+").value_or(0)";
                    if (type.is_signed()) {
                        // Bound the extra paths to one sign split in the fixed prefix.
                        if (sign_byte || !payload.empty()) raw_layout=false;
                        sign_byte=bits/8+(opt.little?type.bits/8-1:0);
                    }
                    raw_arguments+=read;
                    field_ends.push_back((bits+type.bits)/8);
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
                        if (pos%8==0) field_ends.push_back(pos/8+1);
                        if (!packed.empty()) packed+=" | ";
                        packed+="(((("+input+"["+raw_position(pos/8)+"] >> "+
                            std::to_string(8-pos%8-take)+") & "+mask+") as UInt[64]) << "+
                            std::to_string(type.bits-j-take)+")";
                        j+=take;
                    }
                    read="("+packed+").try_as::["+type.display()+"]().ok().value_or(0)";
                    raw_arguments+=read;
                }
                if (type.kind==TypeKind::Unsigned && type.bits<=64)
                    sizes[path+field.name]={arg,read,type.bits};
                bits+=type.bits;
            }
            return {arguments,raw_arguments};
        };
        const auto [args,raw_args]=construct(construct,decl,"",0);
        const auto value=name+"("+args+")";
        if (!bits || bits%8)
            throw Diagnostic("E_PROOF_UNKNOWN","not proved: expected whole header bytes",decl.span);
        const auto body=payload+".byte_length()";
        const auto size=position(bits/8);
        const auto encode="encode_"+name+"("+value+")";
        HeaderProof proof{{},bits/8,decl.span,!payload.empty(),prefixed,!minimum.empty(),raw_layout};
        auto root_for=[&](std::string label,const std::string& clauses,bool raw=false) {
            const auto source="function verify_header("+(raw?input+": Bytes":parameters)+") -> Bytes:\n"+clauses;
            auto probe=frontend::parse(source,decl.span.file,limits);
            auto& root=probe.functions.at(0);
            root.name="<prove:"+identity+":"+std::to_string(proof.obligations.size())+">";
            root.span=decl.span;
            root.source_extent.reset();
            proof.obligations.emplace_back(root.name,std::move(label));
            program.functions.push_back(std::move(root));
        };
        const auto guard=minimum.empty()?"":"    requires "+declared+" >= "+minimum+"\n";
        const auto valid=prefixed?body+" <= "+length:length+" == "+body;
        const auto invalid=prefixed?body+" > "+length:length+" != "+body;
        // Each obligation checks its own output length under the same input contract.
        auto add=[&](std::string label,const std::string& postconditions,std::string extra="") {
            std::string requires_size=payload.empty()?"":guard+"    requires "+valid+"\n";
            root_for(label,requires_size+extra+"    ensures result.byte_length() == "+size+"\n"+
                     postconditions+"    return "+encode+".value_or(b\"\")\n");
        };
        add("wire layout",checks);
        add("round trip","    ensures read_"+name+"(result) == Some(("+value+", "+size+"))\n");
        add("header truncation","    ensures scan_"+name+"(result[:"+std::to_string((payload.empty()?bits/8:body_at)-1)+"]) == Ok(None)\n");
        add("trailing byte","    ensures scan_"+name+"(result + b\"!\") == Ok(Some(("+value+", "+size+")))\n");
        if (!payload.empty()) {
            if (body_at<bits/8)
                add("suffix truncation","    ensures scan_"+name+"(result[:result.byte_length()-1]) == Ok(None)\n");
            add("payload truncation","    ensures scan_"+name+"(result[:"+position(body_at)+"-1]) == Ok(None)\n",
                "    requires "+body+" > 0\n");
            add("exact read budget","    ensures scan_"+name+"(result, 0, result.byte_length()) == Ok(Some(("+
                value+", result.byte_length())))\n");
            // Reject a declared size over budget before waiting for the payload.
            add("declared length budget","    ensures scan_"+name+"(result[:"+std::to_string(body_at)+
                "], 0, "+position(body_at)+"-1) == Err("+name+"ReadError.TooLarge)\n",
                "    requires "+body+" > 0\n");
            // Without a suffix the failing read depends on whether the body is empty.
            auto budget="    ensures scan_"+name+"(result, 0, result.byte_length()-1) == Err("+name+"ReadError.TooLarge)\n";
            add("header budget",budget,"    requires "+body+" == 0\n");
            add("payload budget",budget,"    requires "+body+" > 0\n");
            root_for(prefixed?"length overflow":"length mismatch",guard+"    requires "+invalid+"\n    ensures "+encode+
                     " == None\n    return b\"\"\n");
        }
        if (!minimum.empty()) {
            root_for("length underflow","    requires "+declared+" < "+minimum+"\n    ensures "+encode+
                     " == None\n    return b\"\"\n");
        }
        if (proof.raw_input) {
            // Start from arbitrary input, independent of the generated encoder.
            const auto header_size=payload.empty()?bits/8:body_at;
            const auto start=std::to_string(header_size);
            auto end=payload.empty()?start:start+" + "+raw_length;
            const auto available=input+".byte_length()";
            std::size_t begin=0;
            auto scan=[&](std::string label,const std::string& pre,const std::string& expected) {
                auto post="    ensures scan_"+name+"(result) == "+expected+"\n    return "+input+"\n";
                if (sign_byte && *sign_byte<begin) {
                    auto sign=pre+"    requires ("+input+"["+std::to_string(*sign_byte)+"] as UInt[64])";
                    root_for(label+" (nonnegative)",sign+" < 128\n"+post,true);
                    root_for(label+" (negative)",sign+" >= 128\n"+post,true);
                } else root_for(label,pre+post,true);
            };
            // Partition short buffers by the first incomplete integer read.
            std::string matched;
            for (auto limit:field_ends) {
                if (limit>header_size) break;
                auto offset=std::to_string(begin),stop=std::to_string(limit);
                auto short_input=matched+"    requires "+available+" >= "+offset+"\n    requires "+
                                 available+" < "+stop+"\n";
                auto signature=signatures.find(limit);
                if (signature!=signatures.end()) {
                    auto bad="Err("+name+"ReadError.BadMagic)";
                    // A partial signature may already disagree. An empty
                    // fragment is always a prefix, including one-byte magic.
                    if (limit-begin>1) {
                        auto prefix=signature->second+".starts_with("+input+"["+offset+":])\n";
                        scan("bad partial signature at "+offset,short_input+"    requires not "+prefix,bad);
                        short_input+="    requires "+prefix;
                    }
                    auto full=matched+"    requires "+available+" >= "+stop+"\n    requires "+
                              input+"["+offset+":"+stop+"]";
                    scan("bad signature at "+offset,full+" != "+signature->second+"\n",bad);
                    matched=full+" == "+signature->second+"\n";
                }
                scan("short header at byte "+offset,short_input,"Ok(None)");
                begin=limit;
            }
            const auto header=matched+"    requires "+available+" >= "+start+"\n";
            if (payload.empty()) {
                scan("complete header",header,"Ok(Some(("+name+"("+raw_args+"), "+start+")))");
                return proof;
            }
            const auto legal=minimum.empty()?header:header+"    requires "+raw_declared+" >= "+minimum+"\n";
            if (!minimum.empty()) scan("invalid declared size",header+"    requires "+raw_declared+" < "+minimum+"\n",
                 "Err("+name+"ReadError.InvalidSize)");
            scan("incomplete input",legal+"    requires "+end+" > "+available+"\n","Ok(None)");
            // The first missing suffix field is relative to the decoded length.
            for (auto limit:field_ends) {
                if (limit<=body_at) continue;
                auto next=raw_position(limit);
                scan("short suffix at byte "+std::to_string(limit),legal+
                     "    requires "+end+" <= "+available+"\n    requires "+next+" > "+available+"\n","Ok(None)");
                end=next;
            }
            scan("complete input",legal+"    requires "+end+" <= "+available+"\n",
                 "Ok(Some(("+name+"("+raw_args+"), "+end+")))");
        }
        return proof;
    }
    return {};
}
} // namespace lang
