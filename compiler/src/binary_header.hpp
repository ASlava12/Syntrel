#pragma once
#include "lang/frontend.hpp"
#include <algorithm>
#include <set>

namespace lang::frontend {
struct HeaderSize {
    unsigned bits{};
    std::string source;
    std::string other;
    std::uint64_t scale{1},other_scale{1},offset{};
    bool subtract{};
    explicit operator bool() const { return bits || !source.empty(); }
    std::string identity() const {
        if (bits) return std::to_string(bits);
        auto result="field "+source;
        if (scale!=1) result+=" * "+std::to_string(scale);
        if (offset || !other.empty())
            result+=(subtract?" - ":" + ")+(other.empty()?std::to_string(offset):other);
        if (other_scale!=1) result+=" * "+std::to_string(other_scale);
        return result;
    }
};

struct HeaderExtension {
    unsigned bits,tag,small,large;
    bool offset;
};

struct HeaderField {
    std::optional<HeaderExtension> extended;
    std::optional<unsigned> until;
    bool little{},uleb128{},rest{},prefix_int{},body_length{},frame_length{};
    std::string discriminator;
    std::map<std::uint64_t,std::string> cases;
    std::string fallback;
    HeaderSize length,count;
    std::optional<std::uint64_t> mask;
    std::optional<std::pair<std::string,std::uint64_t>> when;
};

struct HeaderBound {
    std::uint64_t bytes;
    bool fixed;
};

// Only earlier, mandatory unsigned fields can supply numeric bounds. An
// unknown layout or overflow keeps the explicit decoder budgets mandatory.
inline std::optional<HeaderBound> binary_header_bound(const hir::StructureDefinition& decl,
                                                      const std::vector<HeaderField>& options,
                                                      std::uint64_t signature) {
    HeaderBound bound{signature,true};
    unsigned partial=0;
    std::map<std::string,std::uint64_t> maxima;
    auto add=[&](std::uint64_t bytes) {
        if (bytes>UINT64_MAX-bound.bytes) return false;
        bound.bytes+=bytes;
        return true;
    };
    auto term=[&](const std::string& field,std::uint64_t scale,std::uint64_t& value) {
        auto it=maxima.find(field);
        if (it==maxima.end() || !scale || it->second>UINT64_MAX/scale) return false;
        value=it->second*scale;
        return true;
    };
    for (std::size_t i=0;i<options.size();++i) {
        const auto& f=decl.fields.at(i);
        const auto& opt=options[i];
        if (opt.rest || opt.until) return {};
        const bool optional=f.type.kind==TypeKind::Named && f.type.nominal=="Option" && f.type.type_arguments.size()==1;
        const auto& type=optional?f.type.type_arguments.front():f.type;
        if (optional || opt.uleb128 || opt.prefix_int || opt.extended || opt.length || opt.count)
            bound.fixed=false;
        if (opt.length || opt.count) {
            const auto& size=opt.length?opt.length:opt.count;
            std::uint64_t n;
            if (size.bits) {
                if (size.bits>=64 || !add(size.bits/8)) return {};
                n=UINT64_MAX>>(64-size.bits);
            } else {
                if (!term(size.source,size.scale,n)) return {};
                if (size.subtract) {
                    // A subtracted field may be zero. Only constants lower the maximum.
                    if (size.offset>n) return {};
                    n-=size.offset;
                } else {
                    auto extra=size.offset;
                    if (!size.other.empty() && !term(size.other,size.other_scale,extra)) return {};
                    if (extra>UINT64_MAX-n) return {};
                    n+=extra;
                }
            }
            if (opt.count) {
                if (!type.is_list() || type.elements.empty()) return {};
                const auto& item=type.elements.front();
                if (!item.is_fixed_integer() || !item.bits || item.bits%8 || n>UINT64_MAX/(item.bits/8))
                    return {};
                n*=item.bits/8;
            }
            if (!add(n)) return {};
        } else if (type.is_array()) {
            if (!type.extent || !add(type.extent)) return {};
        } else {
            if (!type.is_fixed_integer() || !type.bits) return {};
            if (!optional && type.kind==TypeKind::Unsigned && type.bits<=64)
                maxima.emplace(f.name,UINT64_MAX>>(64-type.bits));
            if (opt.prefix_int || opt.uleb128) {
                if (opt.prefix_int) {
                    if (!add(1)) return {};
                    partial=0;
                }
                if (!add((std::uint64_t(type.bits)+6)/7)) return {};
            } else {
                auto bits=std::uint64_t(partial)+type.bits;
                if (opt.extended) {
                    const auto& e=*opt.extended;
                    bits=partial+e.bits;
                    if (!add(std::max(e.small,e.large)/8)) return {};
                }
                if (!add(bits/8)) return {};
                partial=bits%8;
            }
        }
    }
    if (partial) return {};
    return bound;
}

// Build ordinary definitions for the existing parser and type checker. Only
// identifiers from name(), canonical integers and fixed spellings enter the
// template. No raw attribute text, source fragments or imports are accepted.
inline std::string binary_header_source(hir::StructureDefinition& decl,
                                        const std::vector<HeaderField>& options,
                                        const std::optional<std::string>& magic,
                                        const std::vector<hir::EnumDefinition>& enums,
                                        const auto& resolve,const std::string& reader) {
    if (decl.fields.empty() || !decl.generic_parameters.empty() || !decl.invariants.empty() || decl.noncopyable)
        throw Diagnostic("E_DERIVE","BinaryHeader requires a nonempty plain structure",decl.span);
    decl.binary_layout={"binary_header"};
    decl.binary_rest=options.back().rest;
    const std::string budget_name=decl.name=="max_bytes"?"byte_limit":"max_bytes";
    const std::string limit=decl.binary_rest?"size":budget_name;
    const std::string start_args=decl.binary_rest?"start: UInt[64], size: UInt[64]":"start: UInt[64] = 0";
    const auto& name=decl.name;
    const auto error=name+"ReadError";
    const auto output="Option[("+name+", UInt[64])]";
    std::string read="enum "+error+":\n    InvalidStart\n    BadMagic\n    TooLarge\n    InvalidUtf8(offset: UInt[64])\n    InvalidSize\n"
        "function scan_"+name+"(borrow data: Bytes, "+start_args+", "+budget_name+": UInt[64] = ~0) -> Result["+output+", "+error+"]:\n"
        "    if start > data.byte_length():\n        return Err("+error+".InvalidStart)\n";
    if (decl.binary_rest)
        read+="    if size > "+budget_name+" or size > ~start:\n        return Err("+error+".TooLarge)\n"
              "    if size > data.byte_length() - start:\n        return Ok(None)\n";
    read+="    var cursor = start\n";
    // A field may fit in the input but not in the caller's budget, or vice
    // versa. Never add a wire length to the cursor before checking both.
    auto budget=[&](const std::string& width,const std::string& indent) {
        read+=indent+"if "+width+" > "+limit+" - (cursor - start):\n"+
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
    std::map<std::string,std::size_t> sources;
    unsigned free=8;
    std::vector<std::string> extensions;
    auto part=[&](std::string value) {
        if (!parts.empty()) parts+=", ";
        parts+=value;
    };
    auto finish_byte=[&]() {
        part("("+packed+").to_be_bytes()");
        for (const auto& field:extensions) part(field);
        extensions.clear();
        free=8;
    };
    std::string signature="b\"\"";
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
        signature=literal;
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
    std::string framing;
    if (!reader.empty()) {
        // Only infer a bound when every field has a known maximum wire width.
        std::optional<std::size_t> marker;
        const auto bound=binary_header_bound(decl,options,magic?magic->size():0);
        for (std::size_t i=0;i<options.size();++i) {
            const auto& opt=options[i];
            const auto& field=decl.fields.at(i);
            if (opt.body_length || opt.frame_length) {
                if (marker || (opt.body_length && opt.frame_length))
                    throw Diagnostic("E_DERIVE","choose one @body_length or @frame_length field",field.span);
                marker=i;
            }
        }
        const auto index=marker.value_or(0);
        const auto& field=decl.fields.at(index);
        const auto& type=field.type;
        const auto& opt=options.at(index);
        const bool total=opt.frame_length;
        if (total) {
            // The total must not control the layout used to calculate it.
            for (std::size_t i=0;i<options.size();++i) {
                const auto& item=options[i];
                if ((item.when && item.when->first==field.name) || item.discriminator==field.name ||
                    item.length.source==field.name || item.length.other==field.name ||
                    item.count.source==field.name || item.count.other==field.name)
                    throw Diagnostic("E_DERIVE","@frame_length cannot determine another header field",decl.fields[i].span);
            }
        }
        auto body_size=[&](const std::string& width) {
            const auto value="header."+field.name+" as UInt[64]";
            if (!total) return "            val size = "+value+"\n";
            return "            val total = "+value+"\n"
                   "            if total < "+width+":\n                return Err("+error+".InvalidSize)\n"
                   "            val size = total - ("+width+")\n";
        };
        if (marker) {
            if (decl.binary_rest || type.kind!=TypeKind::Unsigned ||
                type.overflow!=OverflowPolicy::Checked || !type.bits || type.bits>64)
                throw Diagnostic("E_DERIVE","a frame length requires a mandatory UInt[1..64] and no @rest",field.span);
            const std::string limits=bound?
                "max_bytes: UInt[64] = ~0, max_header: UInt[64] = "+std::to_string(bound->bytes):
                "max_bytes: UInt[64], max_header: UInt[64]";
            framing="function parse_frame_"+name+"(data: Bytes) -> Result[Option[("+name+", UInt[64], UInt[64])], "+error+"]:\n"
                    "    effects []\n"
                    "    match scan_"+name+"(data)?:\n"
                    "        case None:\n            return Ok(None)\n"
                    "        case Some((header, used)):\n"
                    +body_size("used")+
                    "            return Ok(Some((header, used, size)))\n"
                    "function decoder_"+name+"("+limits+") -> "+reader+".HeaderBuffer["+name+", "+error+"]:\n"
                    "    return "+reader+".header_buffer(max_header, parse_frame_"+name+", max_bytes)\n";
        } else {
            if (decl.fields.size()!=1 || type.kind!=TypeKind::Unsigned ||
                type.overflow!=OverflowPolicy::Checked || !type.bits || type.bits>64 || (!opt.uleb128 && type.bits%8) ||
                opt.extended || opt.prefix_int)
                throw Diagnostic("E_DERIVE","LengthPrefix requires one UInt field of 1 to 8 whole bytes or @uleb128 UInt[1..64]",field.span);
            if (opt.uleb128) {
                framing="function decoder_"+name+"(max_bytes: UInt[64] = ~0) -> "+reader+".UlebLengthBuffer:\n"
                        "    return "+reader+".UlebLengthBuffer("+std::to_string(type.bits)+", max_bytes, "+signature+")\n";
            } else {
                const auto width=std::to_string(type.bits/8);
                framing="function decoder_"+name+"(max_bytes: UInt[64] = ~0) -> "+reader+".TaggedLengthBuffer:\n"
                        "    return "+reader+".LengthPrefixed("+width+", max_bytes, "+(opt.little?"true":"false")+").tagged("+signature+")\n";
            }
        }
        // The size is derived from the payload, never supplied by the caller.
        // @index is a compiler-only reference to the original field type.
        const std::string payload=name=="payload"?"body_bytes":"payload";
        std::string parameters="borrow "+payload+": Bytes",members;
        const std::set<std::string> reserved{payload,budget_name,"Some","None",name,"encode_"+name};
        std::set<std::string> occupied;
        for (const auto& f:decl.fields) occupied.insert(f.name);
        auto fresh=[&](std::string local) {
            while (occupied.contains(local) || reserved.contains(local)) local+="_";
            return local;
        };
        const auto count=fresh("frame_size"),encoded=fresh("frame_header"),next=fresh("frame_next");
        const auto length=payload+".byte_length()";
        for (std::size_t i=0;i<decl.fields.size();++i) {
            if (i) members+=", ";
            if (i==index) {
                members+=(total?count:length)+".try_as::["+type.display()+"]().ok()?";
                continue;
            }
            auto param=decl.fields[i].name;
            if (reserved.contains(param)) {
                do { param="field_"+param; } while (occupied.contains(param) || reserved.contains(param));
                occupied.insert(param);
            }
            parameters+=", borrow "+param+": @"+std::to_string(i);
            members+=param;
        }
        framing+="function frame_"+name+"("+parameters+", "+budget_name+": UInt[64] = ~0) -> Option[Bytes]:\n"
                 "    if "+length+" > "+budget_name+":\n        return None\n";
        const auto encode="encode_"+name+"("+name+"("+members+"))?";
        if (total && (!bound || !bound->fixed)) {
            // Start at the smallest possible value. With no dependencies on
            // this field, only its own encoded width can grow between passes.
            framing+="    var "+count+" = "+length+"\n"
                     "    while true:\n"
                     "        val "+encoded+" = "+encode+"\n"
                     "        if "+encoded+".byte_length() > ~"+length+":\n            return None\n"
                     "        val "+next+" = "+length+" + "+encoded+".byte_length()\n"
                     "        if "+next+" == "+count+":\n            return Some("+encoded+" + "+payload+")\n"
                     "        if "+next+" < "+count+":\n            return None\n"
                     "        "+count+" = "+next+"\n";
        } else {
            if (total) {
                const auto width=std::to_string(bound->bytes);
                framing+="    if "+width+" > ~"+length+":\n        return None\n"
                         "    val "+count+" = "+length+" + "+width+"\n";
            }
            framing+="    return Some("+encode+" + "+payload+")\n";
        }
        const std::string result_type=marker?name+", ":"";
        const std::string result_value=marker?"header, ":"";
        // max_bytes bounds only the payload. Keep the header's own budget independent.
        framing+="function scan_frame_"+name+"(borrow data: Bytes, start: UInt[64] = 0, max_bytes: UInt[64] = ~0) -> Result[Option[("+result_type+"Bytes, UInt[64])], "+error+"]:\n"
                 "    match scan_"+name+"(data, start)?:\n"
                 "        case None:\n            return Ok(None)\n"
                 "        case Some((header, body)):\n"
                 +body_size("body - start")+
                 "            if size > max_bytes or size > ~body:\n                return Err("+error+".TooLarge)\n"
                 "            if size > data.byte_length() - body:\n                return Ok(None)\n"
                 "            val next = body + size\n"
                 "            return Ok(Some(("+result_value+"data[body:next], next)))\n";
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
        if (opt.body_length) layout+=" body_length";
        if (opt.frame_length) layout+=" frame_length";
        if (opt.extended) {
            const auto& e=*opt.extended;
            if (optional || opt.little || opt.uleb128 || opt.prefix_int || opt.length || opt.count ||
                opt.rest || !opt.discriminator.empty() || e.bits>free || type.kind!=TypeKind::Unsigned ||
                type.overflow!=OverflowPolicy::Checked || type.bits>64 || type.bits<e.bits)
                reject("@extended needs a mandatory UInt up to 64 bits and a prefix fitting the current byte");
            layout+=" extended "+std::to_string(e.bits)+" "+std::to_string(e.tag)+" "+
                std::to_string(e.small)+" "+std::to_string(e.large)+(e.offset?" offset":"");
        }
        if (opt.until) {
            if (!type.is_list() || optional || opt.length || opt.count || opt.rest ||
                i+2!=decl.fields.size() || !options.back().rest || !decl.fields.back().type.is_blob())
                reject("@until requires a mandatory list followed by @rest Bytes or Text");
            layout+=" until "+std::to_string(*opt.until);
        }
        if (opt.rest) {
            if (i+1!=decl.fields.size() || optional || free!=8 || opt.length || opt.count ||
                (!type.is_blob() && !type.is_list()))
                reject("@rest requires a final mandatory byte-aligned Bytes, Text or List field without another size");
            layout+=" rest";
        }
        if (opt.prefix_int) {
            if (!extensions.empty() || optional || opt.little || opt.uleb128 || type.kind!=TypeKind::Unsigned ||
                type.overflow!=OverflowPolicy::Checked || type.bits<free || type.bits>64)
                reject("@prefix_int requires a mandatory UInt fitting the prefix, up to 64 bits, without other encodings");
            layout+=" prefix_int "+std::to_string(free);
        }
        if (opt.uleb128) {
            if (free!=8 || opt.little || type.kind!=TypeKind::Unsigned ||
                type.overflow!=OverflowPolicy::Checked || !type.bits || type.bits>64)
                reject("@uleb128 requires a byte-aligned UInt[1..64] without @little_endian");
            layout+=" uleb128";
        }
        if (opt.count) layout+=" count "+opt.count.identity();
        if (opt.length) layout+=" length "+opt.length.identity();
        if (opt.when) {
            layout+=" when "+opt.when->first;
            if (opt.mask) layout+=" & "+std::to_string(*opt.mask);
            layout+=" "+std::to_string(opt.when->second);
        }
        decl.binary_layout.push_back(std::move(layout));
        // Bind the root before exposing this field. Imported and nested
        // members are validated once the HIR has resolved module identities.
        auto selector=[&](const std::string& path,std::optional<std::uint64_t> expected={}) {
            auto dot=path.find('.');
            auto source=sources.find(path.substr(0,dot));
            if (source==sources.end()) reject("expected an earlier mandatory field for '"+path+"'");
            decl.binary_selectors.push_back({source->second,path,expected,f.span});
            return "v"+std::to_string(source->second)+(dot==path.npos?"":path.substr(dot));
        };
        // A named size consumes no additional bytes. Check the original
        // value on write, including when several fields share one source.
        auto emit_size=[&](const HeaderSize& size,const std::string& measured) {
            const auto n="n"+id;
            if (size.bits) {
                const auto width="UInt["+std::to_string(size.bits)+"]";
                load_field("length"+id,"data.read_"+order+"_at::["+width+"](cursor)",size.bits/8);
                read+="    val "+n+" = length"+id+" as UInt[64]\n";
                write+="    val "+n+" = "+measured+".try_as::["+width+"]().ok()?\n";
                part(n+".to_"+order+"_bytes()");
            } else {
                const auto source=selector(size.source);
                const auto other=size.other.empty()?std::string{}:selector(size.other);
                // Check intermediate results before operating, including on encode.
                auto compute=[&](std::string& code,bool reading) {
                    auto guard=[&](const std::string& condition,const std::string& variant) {
                        auto failure=reading?"Err("+error+"."+variant+")":std::string("None");
                        code+="    if "+condition+":\n        return "+failure+"\n";
                    };
                    auto term=[&](const std::string& dest,const std::string& field,std::uint64_t scale) {
                        auto base=scale==1?dest:"base"+dest;
                        code+="    val "+base+" = "+field+" as UInt[64]\n";
                        if (scale!=1) {
                            guard(base+" > "+std::to_string(UINT64_MAX/scale),"TooLarge");
                            code+="    val "+dest+" = "+base+" * "+std::to_string(scale)+"\n";
                        }
                    };
                    const bool combine=size.offset || !other.empty();
                    const auto left=combine?"left"+id:n;
                    term(left,reading?source:"value."+size.source,size.scale);
                    if (!combine) return;
                    const auto right=other.empty()?std::to_string(size.offset):"right"+id;
                    if (!other.empty()) term(right,reading?other:"value."+size.other,size.other_scale);
                    if (size.subtract) guard(left+" < "+right,"InvalidSize");
                    else guard(right+" > ~"+left,"TooLarge");
                    code+="    val "+n+" = "+left+(size.subtract?" - ":" + ")+right+"\n";
                };
                compute(read,true);
                compute(write,false);
                write+="    if "+measured+" != "+n+":\n        return None\n";
            }
        };
        auto codec_function=[](const std::string& codec,const std::string& prefix) {
            const auto dot=codec.rfind('.');
            if (dot==std::string::npos) return prefix+codec;
            return codec.substr(0,dot+1)+prefix+codec.substr(dot+1);
        };
        // A complete declared region turns a short child or an overrun into
        // InvalidSize. Always keep offsets relative to the caller's buffer.
        auto scan_nested=[&](const std::string& codec,const std::string& indent,const std::string& dest,
                             const std::string& remaining,bool bounded) {
            std::string code;
            const auto cause=codec+"ReadError";
            const auto incomplete=bounded?"Err("+error+".InvalidSize)":"Ok(None)";
            code+=indent+"val ("+dest+", next"+id+") = match "+codec_function(codec,"scan_")+
                  "(data, cursor, "+remaining+"):\n"+
                  indent+"    case Ok(Some(pair)):\n"+indent+"        pair\n"+
                  indent+"    case Ok(None):\n"+indent+"        return "+incomplete+"\n";
            for (std::string variant:{"InvalidStart","TooLarge","BadMagic","InvalidUtf8(offset)","InvalidSize"}) {
                const auto mapped=bounded && variant=="TooLarge"?"InvalidSize":variant;
                code+=indent+"    case Err("+cause+"."+variant+"):\n"+
                      indent+"        return Err("+error+"."+mapped+")\n";
            }
            return code;
        };
        auto exact_nested=[&](const std::string& codec,const std::string& indent,const std::string& dest) {
            const auto n="n"+id;
            return indent+"if "+n+" > data.byte_length() - cursor:\n"+indent+"    return Ok(None)\n"+
                   scan_nested(codec,indent,dest,n,true)+
                   indent+"if next"+id+" - cursor != "+n+":\n"+indent+"    return Err("+error+".InvalidSize)\n";
        };
        if (!opt.discriminator.empty()) {
            if (!opt.length || opt.count || optional || free!=8 || type.kind!=TypeKind::Named ||
                !type.type_arguments.empty())
                reject("@switch requires @length and a mandatory byte-aligned enum field");
            const auto& ty=type.nominal;
            auto enumeration=std::find_if(enums.begin(),enums.end(),[&](const auto& e){return e.name==ty;});
            if (enumeration==enums.end() || !enumeration->generic_parameters.empty())
                reject("@switch requires a non-generic enum declared in this module");
            decl.binary_switches.push_back(i);
            auto& descriptor=decl.binary_layout.back();
            descriptor+=" switch "+opt.discriminator;
            const auto source=selector(opt.discriminator,opt.cases.rbegin()->first);
            const auto tag="value."+opt.discriminator, body="body"+id, n="n"+id;
            std::string branches;
            const auto need_data="            if "+n+" > data.byte_length() - cursor:\n                return Ok(None)\n";
            std::map<std::string,bool> used;
            write+="    val "+body+" = match "+member+":\n";
            auto branch=[&](const std::string& code,const std::string& variant,bool fallback) {
                auto it=std::find_if(enumeration->variants.begin(),enumeration->variants.end(),
                                     [&](const auto& item){return item.name==variant;});
                if (it==enumeration->variants.end() || !used.emplace(variant,true).second)
                    reject("unknown or repeated @switch variant '"+variant+"'");
                const auto& fields=it->fields;
                if (fields.size()>1 || (fallback && (fields.empty() || fields.front().type.kind!=TypeKind::Bytes)))
                    reject("@switch variants take at most one value and fallback requires Bytes");
                const auto ctor=ty+"."+variant;
                descriptor+=" "+code+":"+variant;
                branches+="        case "+code+":\n";
                write+="        case "+ctor+(fields.empty()?"":"(payload)")+":\n";
                if (fallback) {
                    // Unknown payloads must not bypass the checks for known tags.
                    for (const auto& entry:opt.cases)
                        write+="            if "+tag+" == "+std::to_string(entry.first)+":\n                return None\n";
                } else write+="            if "+tag+" != "+code+":\n                return None\n";
                auto exact=[&](unsigned width) {
                    branches+="            if "+n+" != "+std::to_string(width)+":\n"
                              "                return Err("+error+".InvalidSize)\n";
                };
                if (fields.empty()) {
                    exact(0);
                    branches+="            "+ctor+"\n";
                    write+="            b\"\"\n";
                    return;
                }
                const auto& payload=fields.front().type;
                descriptor+="("+payload.display()+")";
                if (payload.kind==TypeKind::Bytes) {
                    branches+=need_data+"            "+ctor+"(data[cursor:cursor + "+n+"])\n";
                    write+="            payload\n";
                } else if (payload.is_fixed_integer() && payload.overflow==OverflowPolicy::Checked &&
                           payload.bits>=8 && payload.bits%8==0) {
                    exact(payload.bits/8);
                    branches+=need_data+"            val number = data.read_"+order+"_at::["+payload.display()+
                              "](cursor).ok_or("+error+".InvalidSize)?\n            "+ctor+"(number)\n";
                    write+="            payload.to_"+order+"_bytes()\n";
                } else if (payload.kind==TypeKind::Named && payload.type_arguments.empty()) {
                    const auto codec=resolve(payload.nominal);
                    branches+=exact_nested(codec,"            ","decoded")+"            "+ctor+"(decoded)\n";
                    write+="            "+codec_function(codec,"encode_")+"(payload)?\n";
                } else reject("@switch expects Bytes, a byte-aligned integer, a BinaryHeader structure or an empty variant");
            };
            for (const auto& [code,variant]:opt.cases) branch(std::to_string(code),variant,false);
            branch("_",opt.fallback,true);
            if (used.size()!=enumeration->variants.size()) reject("@switch must cover every enum variant");
            emit_size(opt.length,body+".byte_length()");
            budget(n,"    ");
            read+="    if "+n+" > ~cursor:\n        return Err("+error+".TooLarge)\n"
                  "    val "+v+" = match "+source+":\n"+branches+"    cursor += "+n+"\n";
            part(body);
            continue;
        }
        auto begin_optional=[&] {
            const auto& [key,expected]=*opt.when;
            // The parser already checked that expected is a subset of the
            // mask. Checking the mask width therefore covers both operands.
            const auto source=selector(key,opt.mask.value_or(expected));
            auto test=[&](const std::string& field) {
                auto operand=opt.mask?"("+field+" & "+std::to_string(*opt.mask)+")":field;
                return operand+" == "+std::to_string(expected)+":\n";
            };
            read+="    val "+v+" = if "+test(source);
            write+="    val b"+id+" = if "+test("value."+key);
        };
        auto end_optional=[&](const std::string& encoded) {
            read+="        Some(field)\n    else:\n        None\n";
            write+="        "+encoded+"\n    else:\n        if "+member+".is_some():\n            return None\n        b\"\"\n";
            part("b"+id);
        };
        const bool list=type.is_list();
        if (opt.count && !list) reject("@count requires a list");
        if (list && !opt.rest && !opt.until && bool(opt.count)==bool(opt.length))
            reject("List[T] requires @count, @length, @until or @rest");
        if (type.is_array()) {
            if (type.sequence_element()!=Type::natural(8) || free!=8 || opt.little || opt.length)
                reject("fixed byte fields require byte-aligned Array[UInt[8], N] without a length or byte order");
            // @i in this private template refers to the field's type. Never
            // splice a length expression or its identifiers into generated code.
            const auto width="@"+id;
            const std::string indent=optional?"        ":"    ";
            if (optional) begin_optional();
            budget(width,indent);
            read+=indent+"if "+width+" > data.byte_length() - cursor:\n"+
                  indent+"    return Ok(None)\n";
            extract(optional?"field":v,"data[cursor:cursor + "+width+"].to_array("+width+")",indent);
            read+=indent+"cursor += "+width+"\n";
            if (optional) end_optional(member+"?.to_bytes()");
            else part(member+".to_bytes()");
            continue;
        }
        if (list || type.kind==TypeKind::Named) {
            if (optional && list) reject("optional lists are not supported");
            if (free!=8) reject("nested fields and lists must be byte-aligned");
            if (opt.length && optional) reject("@length requires a mandatory nested structure");
            const auto& item=list?type.elements.front():type;
            const bool nested=item.kind==TypeKind::Named && item.type_arguments.empty();
            if (!nested && !(item.is_fixed_integer() && item.overflow==OverflowPolicy::Checked &&
                             item.bits>=8 && item.bits%8==0))
                reject("expected a list of byte-aligned integers or BinaryHeader structures");
            if (opt.little && nested && !opt.count.bits && !opt.length.bits)
                reject("declare byte order on the fields of the nested structure");
            const auto ty=nested?item.nominal:item.display();
            const auto codec=nested?resolve(ty):ty;
            const auto n="n"+id, chunks="chunks"+id;
            const std::string indent=(list || optional)?"        ":"    ";
            const auto dest=list?"element"+id:optional?"field":v;
            const bool bounded=list && (opt.length || opt.rest || opt.until);
            const auto end="end"+id, body="body"+id;
            if (!list && opt.length) {
                decl.binary_sized_children.push_back(i);
                write+="    val "+body+" = "+codec_function(codec,"encode_")+"("+member+")?\n";
                emit_size(opt.length,body+".byte_length()");
                budget(n,"    ");
                read+="    if "+n+" > ~cursor:\n        return Err("+error+".TooLarge)\n"+
                      exact_nested(codec,"    ",v)+"    cursor = next"+id+"\n";
                part(body);
                sources.emplace(f.name,i);
                continue;
            }
            if (list) {
                // Assemble variable-width items before measuring their byte length.
                if (!bounded) emit_size(opt.count,member+".length()");
                write+="    var "+chunks+": List[Bytes] = []\n"
                       "    for item in "+member+":\n";
                auto encoded=nested?codec_function(codec,"encode_")+"(item)?":"item.to_"+order+"_bytes()";
                if (opt.until) {
                    // A marker can only be recognized at an item boundary.
                    const auto marker=std::to_string(*opt.until);
                    write+="        val chunk = "+encoded+"\n"
                           "        if chunk.is_empty() or chunk[0] == "+marker+":\n"
                           "            return None\n"
                           "        "+chunks+".append(chunk)\n"
                           "    if not value."+decl.fields.back().name+".is_empty():\n"
                           "        "+chunks+".append(("+marker+" as UInt[8]).to_be_bytes())\n";
                } else if (nested) {
                    // A zero-byte child has no boundary on the wire. The count
                    // preflight also assumes at least one byte per item.
                    write+="        val chunk = "+encoded+"\n"
                           "        if chunk.is_empty():\n            return None\n"
                           "        "+chunks+".append(chunk)\n";
                } else write+="        "+chunks+".append("+encoded+")\n";
                write+="    val "+body+" = b\"\".join("+chunks+")\n";
                const auto stride=std::to_string(nested?1:item.bits/8);
                if (bounded) {
                    if (opt.rest || opt.until) read+="    val "+n+" = size - (cursor - start)\n";
                    else emit_size(opt.length,body+".byte_length()");
                    budget(n,"    ");
                    read+="    if "+n+" > ~cursor:\n        return Err("+error+".TooLarge)\n";
                    if (!opt.until && !nested && item.bits!=8)
                        read+="    if "+n+" % "+stride+" != 0:\n        return Err("+error+".InvalidSize)\n";
                    read+="    if "+n+" > data.byte_length() - cursor:\n        return Ok(None)\n"
                          "    val "+end+" = cursor + "+n+"\n";
                } else {
                    // Do not multiply an untrusted element count by a wire size.
                    read+="    if "+n+" > ("+limit+" - (cursor - start)) // "+stride+
                          " or "+n+" > (~cursor) // "+stride+":\n        return Err("+error+".TooLarge)\n";
                    if (!nested)
                        read+="    if "+n+" > (data.byte_length() - cursor) // "+stride+":\n        return Ok(None)\n";
                }
                read+="    var "+v+": List["+ty+"] = []\n"
                      "    while "+(bounded?"cursor < "+end:v+".length() < "+n)+":\n";
                if (opt.until) {
                    read+="        if data[cursor] == "+std::to_string(*opt.until)+":\n"
                          "            cursor += 1\n"
                          "            if cursor == "+end+":\n"
                          "                return Err("+error+".InvalidSize)\n"
                          "            break\n";
                    if (!nested && item.bits!=8)
                        read+="        if "+end+" - cursor < "+stride+":\n"
                              "            return Err("+error+".InvalidSize)\n";
                }
            }
            if (nested) {
                if (optional) begin_optional();
                read+=scan_nested(codec,indent,dest,bounded?end+" - cursor":limit+" - (cursor - start)",bounded);
                if (bounded)
                    read+=indent+"if next"+id+" <= cursor or next"+id+" > "+end+":\n"+
                          indent+"    return Err("+error+".InvalidSize)\n";
                else if (list)
                    read+=indent+"if next"+id+" <= cursor:\n"+
                          indent+"    return Err("+error+".InvalidSize)\n";
                read+=indent+"cursor = next"+id+"\n";
                if (!list) {
                    const auto encoded=codec_function(codec,"encode_")+"("+(optional?member+"?":member)+")?";
                    if (optional) end_optional(encoded);
                    else part(encoded);
                }
            } else {
                load_field(dest,"data.read_"+order+"_at::["+ty+"](cursor)",item.bits/8,indent);
            }
            if (!list && !optional) sources.emplace(f.name,i);
            if (list) {
                read+="        "+v+".append("+dest+")\n";
                part(body);
            }
            continue;
        }
        if (opt.length || type.is_blob()) {
            if (!type.is_blob() || (!opt.length && !opt.rest) || optional || free!=8)
                reject("@length requires an unconditional byte-aligned Text or Bytes field");
            if (opt.little && !opt.length.bits) reject("declare byte order on the length source field");
            const auto n="n"+id;
            if (opt.rest) read+="    val "+n+" = size - (cursor - start)\n";
            else emit_size(opt.length,member+".byte_length()");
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
        if (!optional && positive) sources.emplace(f.name,i);
        // A prefix byte can contain several tags. Read it once, consume
        // extensions in declaration order and emit them after the packed byte.
        if (opt.extended) {
            const auto& e=*opt.extended;
            if (free==8) {
                byte="byte"+id;
                load_field(byte,"data.get(cursor)",1);
                packed.clear();
            }
            free-=e.bits;
            const auto shift=std::to_string(free), mask=std::to_string((1u<<e.bits)-1);
            const auto first=std::to_string(e.tag), second=std::to_string(e.tag+1);
            const auto boundary=std::to_string((std::uint64_t{1}<<e.small)+(e.offset?e.tag:0));
            const auto tag="tag"+id, number="number"+id, extra="extra"+id;
            read+="    val "+tag+" = ("+byte+" >> "+shift+") & "+mask+"\n"
                  "    var "+number+" = "+tag+" as UInt[64]\n";
            write+="    val "+number+" = "+member+" as UInt[64]\n"
                   "    var "+tag+": UInt[8] = 0\n"
                   "    var "+extra+" = b\"\"\n"
                   "    if "+number+" < "+first+":\n"
                   "        "+tag+" = "+number+".try_as::[UInt[8]]().ok()?\n";
            for (bool high : {false,true}) {
                const auto width=high?e.large:e.small;
                const auto ty="UInt["+std::to_string(width)+"]";
                const auto& code=high?second:first;
                const auto& base=high?boundary:first;
                const auto raw="raw"+id+(high?"b":"a");
                read+=std::string(high?"    elif ":"    if ")+tag+" == "+code+":\n";
                load_field(raw,"data.read_be_at::["+ty+"](cursor)",width/8,"        ");
                read+="        "+number+" = ("+raw+" as UInt[64])"+(e.offset?" + "+base:"")+"\n";
                if (!e.offset)
                    read+="        if "+number+" < "+base+":\n            return Err("+error+".InvalidSize)\n";
                write+=high?"    else:\n":"    elif "+number+" < "+boundary+":\n";
                write+="        "+tag+" = "+code+"\n"
                       "        "+extra+" = ("+number+(e.offset?" - "+base:"")+").try_as::["+ty+"]().ok()?.to_be_bytes()\n";
            }
            if (e.tag+1<(1u<<e.bits)-1)
                read+="    elif "+tag+" > "+second+":\n        return Err("+error+".InvalidSize)\n";
            read+="    val "+v+" = match "+number+".try_as::["+type.display()+"]():\n"
                  "        case Ok(n):\n            n\n"
                  "        case Err(_):\n            return Err("+error+".InvalidSize)\n";
            if (!packed.empty()) packed+=" | ";
            packed+="("+tag+" << "+shift+")";
            extensions.push_back(extra);
            if (!free) finish_byte();
            continue;
        }
        if (opt.uleb128 || opt.prefix_int) {
            if (optional) begin_optional();
            const std::string indent=optional?"        ":"    ";
            const auto inner=indent+"    ";
            const auto acc="acc"+id, shift="shift"+id, octet="octet"+id;
            const auto left="left"+id, buffer="encoded"+id;
            const auto prefix=std::to_string((1u<<free)-1);
            // RFC 7541: an all-ones prefix requires a continuation even
            // when the remaining value is zero. Preserve the earlier flags.
            if (opt.prefix_int) {
                if (free==8) {
                    byte="head"+id;
                    load_field(byte,"data.get(cursor)",1);
                    packed="0 as UInt[8]";
                }
                read+="    var "+acc+" = (("+byte+" & "+prefix+") as UInt[64])\n";
            } else read+=indent+"var "+acc+": UInt[64] = 0\n";
            const auto loop=opt.prefix_int?inner:indent;
            const auto step=loop+"    ";
            if (opt.prefix_int) read+=indent+"if "+acc+" == "+prefix+":\n";
            // Cap the group count before shifting. With a prefix, adding
            // the initial value can overflow even if every group fits.
            const auto last=(bits-1)/7*7;
            const auto mask=(1u<<(bits-last))-1;
            read+=loop+"var "+shift+": UInt[64] = 0\n"+loop+"while true:\n";
            load_field(octet,"data.get(cursor)",1,step);
            read+=step+"if ("+shift+" == "+std::to_string(last)+" and "+octet+" > "+std::to_string(mask)+")";
            if (!opt.prefix_int) read+=" or ("+shift+" != 0 and "+octet+" == 0)";
            read+=":\n"+step+"    return Err("+error+".InvalidSize)\n";
            const auto digit="((("+octet+" & 127) as UInt[64]) << "+shift+")";
            if (opt.prefix_int) {
                const auto max=std::to_string(UINT64_MAX>>(64-bits));
                read+=step+"val delta = "+digit+"\n"+
                      step+"if delta > ("+max+" as UInt[64]) - "+acc+":\n"+
                      step+"    return Err("+error+".InvalidSize)\n"+
                      step+acc+" += delta\n";
            } else read+=step+acc+" = "+acc+" | "+digit+"\n";
            read+=step+"if "+octet+" < 128:\n"+step+"    break\n"+step+shift+" += 7\n";
            extract(optional?"field":v,acc+".try_as::["+type.display()+"]().ok()",indent);
            write+=indent+"var "+left+" = "+(optional?"("+member+"?)":member)+" as UInt[64]\n";
            if (opt.prefix_int) {
                write+="    val head"+id+" = "+packed+"\n"
                       "    val b"+id+" = if "+left+" < "+prefix+":\n"
                       "        (head"+id+" | "+left+".try_as::[UInt[8]]().ok()?).to_be_bytes()\n"
                       "    else:\n        "+left+" = "+left+" - "+prefix+"\n"
                       "        var "+buffer+" = (head"+id+" | "+prefix+").to_be_bytes()\n";
                free=8;
            } else write+=indent+"var "+buffer+" = b\"\"\n";
            write+=loop+"while "+left+" >= 128:\n"+
                   step+buffer+" = "+buffer+" + (("+left+" & 127) | 128).try_as::[UInt[8]]().ok()?.to_be_bytes()\n"+
                   step+left+" = "+left+" >> 7\n";
            const auto encoded=buffer+" + "+left+".try_as::[UInt[8]]().ok()?.to_be_bytes()";
            if (opt.prefix_int) {
                write+=loop+encoded+"\n";
                part("b"+id);
            } else if (optional) end_optional(encoded);
            else part(encoded);
            continue;
        }
        if (free!=8 || bits%8!=0) {
            if (!positive || optional || opt.little || bits>64)
                reject("packed fields require unconditional UInt of at most 64 bits, most significant bit first");
            // Split at byte boundaries. Each shift is strictly less than
            // the operand width, even for an unaligned 64-bit field.
            std::string decoded;
            for (unsigned left=bits;left;) {
                if (free==8) {
                    byte="byte"+id+"_"+std::to_string(left);
                    load_field(byte,"data.get(cursor)",1);
                    packed.clear();
                }
                const auto take=std::min(free,left);
                free-=take;
                left-=take;
                const auto shift=std::to_string(free), mask=std::to_string((1u<<take)-1);
                const auto position=std::to_string(left);
                if (!packed.empty()) packed+=" | ";
                if (!decoded.empty()) decoded+=" | ";
                if (take==bits) {
                    packed+="(("+member+" as UInt[8]) << "+shift+")";
                    decoded="(("+byte+" >> "+shift+") & "+mask+")";
                } else {
                    packed+="(((("+member+" as UInt[64]) >> "+position+") & "+mask+").try_as::[UInt[8]]().ok()? << "+shift+")";
                    decoded+="(((("+byte+" >> "+shift+") & "+mask+") as UInt[64]) << "+position+")";
                }
                if (!free) finish_byte();
            }
            extract(v,"("+decoded+").try_as::[UInt["+std::to_string(bits)+"]]().ok()","    ");
            continue;
        }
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
    const std::string arguments=decl.binary_rest?"data, 0, data.byte_length()":"data";
    read+="function read_"+name+"(borrow data: Bytes) -> "+output+":\n"
          "    return scan_"+name+"("+arguments+").ok()?\n";
    return read+framing+write+"    return Some(b\"\".join(["+parts+"]))\n";
}
} // namespace lang::frontend
