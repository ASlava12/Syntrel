#pragma once
#include "lang/frontend.hpp"

namespace lang::frontend {
struct HeaderField {
    bool little{};
    unsigned length{};
    std::optional<std::pair<std::string,std::uint64_t>> when;
};

// Build two ordinary functions for the existing parser and type checker. Only
// identifiers from name(), canonical integers and fixed spellings enter the
// template. No raw attribute text, source fragments or imports are accepted.
inline std::string binary_header_source(const hir::StructureDefinition& decl,
                                        const std::vector<HeaderField>& options) {
    if (decl.fields.empty() || !decl.generic_parameters.empty() || !decl.invariants.empty() || decl.noncopyable)
        throw Diagnostic("E_DERIVE","BinaryHeader requires a nonempty plain structure",decl.span);
    const auto& name=decl.name;
    std::string read="function read_"+name+"(borrow data: Bytes) -> Option[("+name+", UInt[64])]:\n    var cursor: UInt[64] = 0\n";
    std::string write="function encode_"+name+"(borrow value: "+name+") -> Option[Bytes]:\n";
    std::string args,parts,packed,byte;
    std::map<std::string,std::pair<std::string,unsigned>> sources;
    unsigned free=8;
    auto part=[&](std::string value) {
        if (!parts.empty()) parts+=", ";
        parts+=value;
    };
    for (std::size_t i=0;i<decl.fields.size();++i) {
        const auto& f=decl.fields[i];
        const auto& opt=options.at(i);
        auto reject=[&](std::string message) { throw Diagnostic("E_DERIVE",std::move(message),f.span); };
        if (f.mutable_field || f.module_only || f.initializer)
            reject("BinaryHeader fields must be immutable and have no default or visibility restriction");
        const auto id=std::to_string(i), v="v"+id, member="value."+f.name;
        if (i) args+=", ";
        args+=v;
        const bool optional=f.type.kind==TypeKind::Named && f.type.nominal=="Option" && f.type.type_arguments.size()==1;
        if (optional!=opt.when.has_value()) reject("@when and Option[T] must be used together");
        const auto& type=optional?f.type.type_arguments.front():f.type;
        const std::string order=opt.little?"le":"be";
        if (opt.length || type.is_blob()) {
            if (!type.is_blob() || !opt.length || optional || free!=8)
                reject("@length requires an unconditional byte-aligned Text or Bytes field");
            const auto width="UInt["+std::to_string(opt.length)+"]", n="n"+id;
            read+="    val "+n+" = data.read_"+order+"_at::["+width+"](cursor)? as UInt[64]\n";
            read+="    cursor += "+std::to_string(opt.length/8)+"\n";
            read+="    if "+n+" > data.byte_length() - cursor:\n        return None\n";
            read+="    val "+v+" = data[cursor:cursor + "+n+"]"+(type.is_text()?".decode_utf8().ok()?":"")+"\n";
            read+="    cursor += "+n+"\n";
            write+="    val "+n+" = "+member+".byte_length().try_as::["+width+"]().ok()?\n";
            part(n+".to_"+order+"_bytes()");
            part(member+(type.is_text()?".encode_utf8()":""));
            continue;
        }
        if (!type.is_fixed_integer() || type.overflow!=OverflowPolicy::Checked)
            reject("BinaryHeader requires fixed-width UInt or Int fields");
        const unsigned bits=type.bits;
        const bool positive=type.kind==TypeKind::Unsigned;
        if (!optional && positive) sources.emplace(f.name,std::pair{v,bits});
        if (bits<8) {
            if (!positive || optional || opt.little || bits>free)
                reject("packed fields must be unconditional UInt values fitting the current byte");
            if (free==8) {
                byte="byte"+id;
                read+="    val "+byte+" = data.get(cursor)?\n    cursor += 1\n";
                packed.clear();
            }
            free-=bits;
            const auto shift=std::to_string(free), mask=std::to_string((1u<<bits)-1);
            // The first field of a group reads the byte. Reuse it for all members.
            if (!packed.empty()) packed+=" | ";
            packed+="(("+member+" as UInt[8]) << "+shift+")";
            read+="    val "+v+" = (("+byte+" >> "+shift+") & "+mask+").try_as::[UInt["+std::to_string(bits)+"]]().ok()?\n";
            if (!free) {
                part("("+packed+").to_be_bytes()");
                free=8;
            }
            continue;
        }
        if (free!=8) reject("complete the packed byte before a byte-aligned field");
        if (bits!=8 && bits!=16 && bits!=32 && bits!=64) reject("expected 8, 16, 32 or 64 bits");
        const auto load="data.read_"+order+"_at::["+type.display()+"](cursor)?";
        const auto advance="cursor += "+std::to_string(bits/8)+"\n";
        const auto store=".to_"+order+"_bytes()";
        if (!optional) {
            read+="    val "+v+" = "+load+"\n    "+advance;
            part(member+store);
            continue;
        }
        const auto& [key,expected]=*opt.when;
        auto found=sources.find(key);
        if (found==sources.end()) reject("@when requires an earlier unconditional UInt field");
        const auto& [source,width]=found->second;
        if (width<64 && expected>=(std::uint64_t{1}<<width)) reject("@when value does not fit its field");
        auto test=" == "+std::to_string(expected)+":\n";
        read+="    val "+v+" = if "+source+test+"        val field = "+load+"\n        "+advance+
              "        Some(field)\n    else:\n        None\n";
        write+="    val b"+id+" = if value."+key+test+"        "+member+"?"+store+
               "\n    else:\n        if "+member+".is_some():\n            return None\n        b\"\"\n";
        part("b"+id);
    }
    if (free!=8) throw Diagnostic("E_DERIVE","incomplete final packed byte",decl.fields.back().span);
    return read+"    return Some(("+name+"("+args+"), cursor))\n"+write+"    return Some(b\"\".join(["+parts+"]))\n";
}
} // namespace lang::frontend
