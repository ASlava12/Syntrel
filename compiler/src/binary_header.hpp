#pragma once
#include "lang/frontend.hpp"

namespace lang::frontend {
struct HeaderSize {
    unsigned bits{};
    std::string source;
    explicit operator bool() const { return bits || !source.empty(); }
    std::string identity() const { return bits?std::to_string(bits):"field "+source; }
};

struct HeaderField {
    bool little{};
    HeaderSize length,count;
    std::optional<std::pair<std::string,std::uint64_t>> when;
};

// Build ordinary definitions for the existing parser and type checker. Only
// identifiers from name(), canonical integers and fixed spellings enter the
// template. No raw attribute text, source fragments or imports are accepted.
inline std::string binary_header_source(hir::StructureDefinition& decl,
                                        const std::vector<HeaderField>& options,
                                        const std::optional<std::string>& magic,
                                        const auto& resolve) {
    if (decl.fields.empty() || !decl.generic_parameters.empty() || !decl.invariants.empty() || decl.noncopyable)
        throw Diagnostic("E_DERIVE","BinaryHeader requires a nonempty plain structure",decl.span);
    decl.binary_layout={"binary_header"};
    const auto& name=decl.name;
    const auto error=name+"ReadError";
    const auto output="Option[("+name+", UInt[64])]";
    std::string read="enum "+error+":\n    InvalidStart\n    BadMagic\n    TooLarge\n    InvalidUtf8(offset: UInt[64])\n"
        "function scan_"+name+"(borrow data: Bytes, start: UInt[64] = 0, max_bytes: UInt[64] = ~0) -> Result["+output+", "+error+"]:\n"
        "    if start > data.byte_length():\n        return Err("+error+".InvalidStart)\n"
        "    var cursor = start\n";
    // A field may fit in the input but not in the caller's budget, or vice
    // versa. Never add a wire length to the cursor before checking both.
    auto budget=[&](const std::string& width,const std::string& indent) {
        read+=indent+"if "+width+" > max_bytes - (cursor - start):\n"+
              indent+"    return Err("+error+".TooLarge)\n";
    };
    auto extract=[&](const std::string& dest,const std::string& expr,const std::string& indent) {
        read+=indent+"val "+dest+" = match "+expr+":\n"+
              indent+"    case Some(found):\n"+indent+"        found\n"+
              indent+"    case None:\n"+indent+"        return Ok(None)\n";
    };
    auto load_field=[&](const std::string& dest,const std::string& expr,unsigned bytes,
                        const std::string& indent="    ") {
        auto width=std::to_string(bytes);
        budget(width,indent);
        extract(dest,expr,indent);
        read+=indent+"cursor += "+width+"\n";
    };
    std::string write="function encode_"+name+"(borrow value: "+name+") -> Option[Bytes]:\n";
    std::string args,parts,packed,byte;
    std::map<std::string,std::pair<std::string,unsigned>> sources;
    unsigned free=8;
    auto part=[&](std::string value) {
        if (!parts.empty()) parts+=", ";
        parts+=value;
    };
    if (magic) {
        // Re-encode the decoded bytes. Quotes, newlines and NUL are data.
        constexpr char hex[]="0123456789abcdef";
        std::string literal="b\"";
        for (unsigned char b:*magic) {
            literal+="\\x";
            literal+=hex[b>>4];
            literal+=hex[b&15];
        }
        literal+='"';
        decl.binary_layout.push_back("magic "+literal);
        part(literal);
        auto width=std::to_string(magic->size());
        budget(width,"    ");
        read+="    val signature = "+literal+"\n"
              "    if data.byte_length() - cursor < "+width+":\n"
              "        if signature.starts_with(data[cursor:]):\n            return Ok(None)\n"
              "        return Err("+error+".BadMagic)\n"
              "    if data[cursor:cursor + "+width+"] != signature:\n        return Err("+error+".BadMagic)\n"
              "    cursor += "+width+"\n";
    }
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
        auto layout=f.name+" "+order;
        if (opt.count) layout+=" count "+opt.count.identity();
        if (opt.length) layout+=" length "+opt.length.identity();
        if (opt.when) layout+=" when "+opt.when->first+" "+std::to_string(opt.when->second);
        decl.binary_layout.push_back(std::move(layout));
        // A named size consumes no additional bytes. Check the original
        // value on write, including when several fields share one source.
        auto emit_size=[&](const HeaderSize& size,bool list) {
            const auto n="n"+id;
            const auto measured=member+(list?".length()":".byte_length()");
            if (size.bits) {
                const auto width="UInt["+std::to_string(size.bits)+"]";
                load_field("length"+id,"data.read_"+order+"_at::["+width+"](cursor)",size.bits/8);
                read+="    val "+n+" = length"+id+" as UInt[64]\n";
                write+="    val "+n+" = "+measured+".try_as::["+width+"]().ok()?\n";
                part(n+".to_"+order+"_bytes()");
            } else {
                auto source=sources.find(size.source);
                if (source==sources.end())
                    reject(std::string(list?"@count":"@length")+" requires an earlier unconditional UInt field");
                read+="    val "+n+" = "+source->second.first+" as UInt[64]\n";
                write+="    if "+measured+" != (value."+size.source+" as UInt[64]):\n        return None\n";
            }
        };
        auto begin_optional=[&] {
            const auto& [key,expected]=*opt.when;
            auto found=sources.find(key);
            if (found==sources.end()) reject("@when requires an earlier unconditional UInt field");
            const auto& [source,width]=found->second;
            if (width<64 && expected>=(std::uint64_t{1}<<width)) reject("@when value does not fit its field");
            auto test=" == "+std::to_string(expected)+":\n";
            read+="    val "+v+" = if "+source+test;
            write+="    val b"+id+" = if value."+key+test;
        };
        auto end_optional=[&](const std::string& encoded) {
            read+="        Some(field)\n    else:\n        None\n";
            write+="        "+encoded+"\n    else:\n        if "+member+".is_some():\n            return None\n        b\"\"\n";
            part("b"+id);
        };
        if (type.is_list()!=bool(opt.count))
            reject("@count and List[T] must be used together");
        if (type.is_list() || type.kind==TypeKind::Named) {
            if ((optional && type.is_list()) || free!=8 || opt.length)
                reject("nested fields and lists must be byte-aligned, without @length or optional lists");
            const bool list=type.is_list();
            const auto& item=list?type.elements.front():type;
            const bool nested=item.kind==TypeKind::Named && item.type_arguments.empty();
            if (!nested && !(item.is_fixed_integer() && item.overflow==OverflowPolicy::Checked &&
                             (item.bits==8 || item.bits==16 || item.bits==32 || item.bits==64)))
                reject("@count requires a list of byte-aligned integers or BinaryHeader structures");
            if (opt.little && (!list || (nested && !opt.count.bits)))
                reject("declare byte order on the fields of the nested structure");
            const auto ty=nested?item.nominal:item.display();
            const auto codec=nested?resolve(ty):ty;
            const auto dot=codec.rfind('.');
            const auto module=dot==std::string::npos?"":codec.substr(0,dot+1);
            const auto child=codec.substr(module.size());
            const auto n="n"+id, chunks="chunks"+id;
            const std::string indent=(list || optional)?"        ":"    ";
            const auto dest=list?"element"+id:optional?"field":v;
            if (list) {
                emit_size(opt.count,true);
                // At least one byte per nested item. Never reserve memory based
                // on an untrusted count or multiply that count by a wire size.
                const auto stride=std::to_string(nested?1:item.bits/8);
                read+="    if "+n+" > (max_bytes - (cursor - start)) // "+stride+
                      " or "+n+" > (~cursor) // "+stride+":\n        return Err("+error+".TooLarge)\n";
                if (!nested)
                    read+="    if "+n+" > (data.byte_length() - cursor) // "+stride+":\n        return Ok(None)\n";
                read+="    var "+v+": List["+ty+"] = []\n"
                      "    while "+v+".length() < "+n+":\n";
                write+="    var "+chunks+": List[Bytes] = []\n"
                       "    for item in "+member+":\n";
            }
            if (nested) {
                if (optional) begin_optional();
                const auto cause=codec+"ReadError";
                read+=indent+"val ("+dest+", next"+id+") = match "+module+"scan_"+child+
                      "(data, cursor, max_bytes - (cursor - start)):\n"+
                      indent+"    case Ok(Some(pair)):\n"+indent+"        pair\n"+
                      indent+"    case Ok(None):\n"+indent+"        return Ok(None)\n";
                for (std::string variant:{"InvalidStart","TooLarge","BadMagic","InvalidUtf8(offset)"})
                    read+=indent+"    case Err("+cause+"."+variant+"):\n"+
                          indent+"        return Err("+error+"."+variant+")\n";
                read+=indent+"cursor = next"+id+"\n";
                const auto encoded=module+"encode_"+child+"("+(list?"item":optional?member+"?":member)+")?";
                if (list) write+="        "+chunks+".append("+encoded+")\n";
                else if (optional) end_optional(encoded);
                else part(encoded);
            } else {
                load_field(dest,"data.read_"+order+"_at::["+ty+"](cursor)",item.bits/8,indent);
                write+="        "+chunks+".append(item.to_"+order+"_bytes())\n";
            }
            if (list) {
                read+="        "+v+".append("+dest+")\n";
                part("b\"\".join("+chunks+")");
            }
            continue;
        }
        if (opt.length || type.is_blob()) {
            if (!type.is_blob() || !opt.length || optional || free!=8)
                reject("@length requires an unconditional byte-aligned Text or Bytes field");
            if (opt.little && !opt.length.bits) reject("declare byte order on the length source field");
            const auto n="n"+id;
            emit_size(opt.length,false);
            budget(n,"    ");
            if (!opt.length.bits || opt.length.bits==64)
                read+="    if "+n+" > ~cursor:\n        return Err("+error+".TooLarge)\n";
            read+="    if "+n+" > data.byte_length() - cursor:\n        return Ok(None)\n";
            const auto slice="data[cursor:cursor + "+n+"]";
            if (type.is_text()) {
                read+="    val "+v+" = match "+slice+".decode_utf8():\n"
                      "        case Ok(text):\n            text\n"
                      "        case Err(EncodingError.InvalidUtf8(offset)):\n"
                      "            return Err("+error+".InvalidUtf8(cursor + offset))\n";
            } else read+="    val "+v+" = "+slice+"\n";
            read+="    cursor += "+n+"\n";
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
                load_field(byte,"data.get(cursor)",1);
                packed.clear();
            }
            free-=bits;
            const auto shift=std::to_string(free), mask=std::to_string((1u<<bits)-1);
            // The first field of a group reads the byte. Reuse it for all members.
            if (!packed.empty()) packed+=" | ";
            packed+="(("+member+" as UInt[8]) << "+shift+")";
            extract(v,"(("+byte+" >> "+shift+") & "+mask+").try_as::[UInt["+std::to_string(bits)+"]]().ok()","    ");
            if (!free) {
                part("("+packed+").to_be_bytes()");
                free=8;
            }
            continue;
        }
        if (free!=8) reject("complete the packed byte before a byte-aligned field");
        if (bits!=8 && bits!=16 && bits!=32 && bits!=64) reject("expected 8, 16, 32 or 64 bits");
        const auto load="data.read_"+order+"_at::["+type.display()+"](cursor)";
        const auto store=".to_"+order+"_bytes()";
        if (!optional) {
            load_field(v,load,bits/8);
            part(member+store);
            continue;
        }
        begin_optional();
        load_field("field",load,bits/8,"        ");
        end_optional(member+"?"+store);
    }
    if (free!=8) throw Diagnostic("E_DERIVE","incomplete final packed byte",decl.fields.back().span);
    read+="    return Ok(Some(("+name+"("+args+"), cursor)))\n";
    read+="function read_"+name+"(borrow data: Bytes) -> "+output+":\n"
          "    return scan_"+name+"(data).ok()?\n";
    return read+write+"    return Some(b\"\".join(["+parts+"]))\n";
}
} // namespace lang::frontend
