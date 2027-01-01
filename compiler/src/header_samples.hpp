#pragma once
#include "binary_bound.hpp"
#include <ostream>

namespace lang {
inline void append_sample_byte(std::string& literal,unsigned byte) {
    constexpr char hex[]="0123456789abcdef";
    literal+="\\x";
    literal+=hex[byte>>4];
    literal+=hex[byte&15];
}

inline void emit_payload_test(std::ostream& out,const std::string& name,const std::string& head,
                              const std::string& wire,std::size_t prefix_size,
                              const std::vector<std::size_t>& sizes,bool declared_only) {
    const auto scan="codec.scan_"+name;
    const auto encode="codec.encode_"+name;
    const auto large="Err(codec."+name+"ReadError.TooLarge)";
    out<<"    val prefix = b\""<<wire<<"\"\n";
    auto variable=[&](std::size_t i) {
        return sizes.size()==1?std::string("data"):"data"+std::to_string(i);
    };
    auto record=[&](std::size_t changed=SIZE_MAX,const std::string& suffix="") {
        std::string result="codec."+name+"("+head;
        for (std::size_t i=0;i<sizes.size();++i) {
            result+=", "+(declared_only?std::string("b\"\""):variable(i));
            if (i==changed) result+=suffix;
        }
        return result+")";
    };
    if (declared_only) {
        // Check the announced size without ever allocating that many bytes.
        out<<"    assert "<<encode<<"("<<record()<<") == None\n"
           <<"    assert "<<scan<<"(prefix, 0, "<<prefix_size<<") == "<<large<<"\n";
        return;
    }
    auto end=prefix_size;
    std::string raw="prefix";
    for (std::size_t i=0;i<sizes.size();++i) {
        std::string literal;
        // Distinguish same-sized fields, including those sharing a length.
        for (std::size_t j=0;j<sizes[i];++j) {
            constexpr unsigned binary[]={0,255,33};
            auto byte=sizes[i]==1?65:sizes[i]==3?binary[j]:j;
            append_sample_byte(literal,(byte+37*i)&255);
        }
        out<<"    val "<<variable(i)<<" = b\""<<literal<<"\"\n";
        raw+=" + "+variable(i);
        end+=sizes[i];
    }
    out<<"    val expected = "<<record()<<"\n"
       <<"    val raw = "<<raw<<"\n"
       <<"    assert "<<encode<<"(expected) == Some(raw)\n";
    for (std::size_t i=0;i<sizes.size();++i) {
        out<<"    assert "<<encode<<"("<<record(i," + b\"!\"")<<") == None\n";
        if (sizes[i])
            out<<"    assert "<<encode<<"("<<record(i,"[:"+std::to_string(sizes[i]-1)+"]")<<") == None\n";
    }
    out<<"    assert "<<scan<<"(raw) == Ok(Some((expected, "<<end<<")))\n"
       <<"    assert "<<scan<<"(b\"!\" + raw + b\"!\", 1, "<<end<<") == Ok(Some((expected, "<<end+1<<")))\n"
       <<"    assert "<<scan<<"(raw, 0, "<<end-1<<") == "<<large<<"\n"
       <<"    for cut in range(0 as UInt[64], "<<end<<" as UInt[64]):\n"
       <<"        assert "<<scan<<"(raw[:cut]) == Ok(None)\n";
}

// Emit ordinary tests. Pack bits independently of the generated codec so a
// symmetric error in encode and scan cannot turn into a passing round trip.
inline void header_samples(std::ostream& out,const hir::Program& program,std::string_view module,
                           const std::string& name,std::optional<std::string_view> selected) {
    if (module.empty() || !program.namespaces || module.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.")!=std::string_view::npos)
        throw Diagnostic("E_ARGUMENT","samples needs an importable module");
    const auto& symbols=program.namespaces->modules.at(std::string(module));
    const auto symbol=symbols.find(name);
    if (symbol==symbols.end() || !symbol->second.exported)
        throw Diagnostic("E_ARGUMENT","samples expects a public BinaryHeader type");
    const auto decl=std::find_if(program.structures.begin(),program.structures.end(),
        [&](const auto& item){return item.name==symbol->second.identity;});
    if (decl==program.structures.end() || !decl->header_layout)
        throw Diagnostic("E_ARGUMENT","samples expects a public BinaryHeader type",symbol->second.span);
    auto unsupported=[](const Span& span) {
        return Diagnostic("E_ARGUMENT","samples expects fixed big-endian UInt fields up to 64 bits, optionally followed by one or more @length(field) Bytes fields",span);
    };
    auto plain=[](const hir::HeaderField& o) {
        return !o.little && !o.extended && !o.until && !o.uleb128 && !o.rest && !o.prefix_int &&
               !o.frame_length && !o.count && !o.mask && !o.when && o.discriminator.empty();
    };
    if (decl->header_layout->signature || !decl->invariants.empty() || decl->fields.empty())
        throw unsupported(decl->span);

    // Resolve each trailing byte string to its length word. Several strings
    // may share a word, and their wire order need not match the word order.
    auto prefix=decl;
    std::size_t count=decl->fields.size();
    while (count && decl->fields[count-1].type.kind==TypeKind::Bytes) --count;
    const auto first_payload=count;
    const bool payload=count!=decl->fields.size();
    std::string path,constructor;
    if (payload) {
        const auto& first=decl->fields.front();
        if (count==1 && first.type.kind==TypeKind::Named) {
            const auto& option=decl->header_layout->fields.front();
            const auto root=symbols.find(first.type.nominal);
            if (!plain(option) || option.length || option.body_length || first.module_only ||
                root==symbols.end() || !root->second.exported) throw unsupported(first.span);
            prefix=std::find_if(program.structures.begin(),program.structures.end(),
                [&](const auto& item){return item.name==root->second.identity;});
            if (prefix==program.structures.end() || !prefix->header_layout || prefix->header_layout->signature ||
                !prefix->invariants.empty()) throw unsupported(first.span);
            path=first.name+".";
            constructor="codec."+first.type.nominal;
            count=prefix->fields.size();
        }
    }
    const auto& fields=prefix->fields;
    std::size_t bits=0;
    std::optional<std::size_t> body;
    for (std::size_t i=0;i<count;++i) {
        const auto& f=fields[i];
        const auto& o=prefix->header_layout->fields.at(i);
        if (f.type.kind!=TypeKind::Unsigned || !f.type.bits || f.type.bits>64 || f.module_only ||
            !plain(o) || o.length) throw unsupported(f.span);
        bits+=f.type.bits;
        if (!payload && o.body_length) body=i;
    }
    if (!bits || bits%8) throw unsupported(decl->span);
    std::vector<std::size_t> sources,groups;
    for (auto i=first_payload;i<decl->fields.size();++i) {
        const auto& field=decl->fields[i];
        const auto& option=decl->header_layout->fields.at(i);
        const auto& len=option.length;
        if (!plain(option) || field.module_only || len.source.empty() || len.bits || len.offset ||
            len.scale!=1 || !len.other.empty() || len.subtract || option.body_length) throw unsupported(field.span);
        std::size_t index=0;
        while (index<count && path+fields[index].name!=len.source) ++index;
        if (index==count) throw unsupported(field.span);
        sources.push_back(index);
        if (std::find(groups.begin(),groups.end(),index)==groups.end()) groups.push_back(index);
    }
    bool found=false;
    using Values=std::vector<std::uint64_t>;
    auto emit=[&](const std::string& id,const Values& values,bool frame=false,bool declared_only=false) {
        if (selected && *selected!=id) return;
        if (!found) out<<"import "<<module<<" as codec\n";
        found=true;
        std::string args,other,wire;
        unsigned byte=0,used=0;
        for (std::size_t i=0;i<count;++i) {
            const auto v=std::to_string(values[i]);
            if (i) args+=", ";
            args+=v;
            if (frame && i!=body) other+=", "+v;
            for (unsigned b=fields[i].type.bits;b;--b) {
                byte=byte*2+((values[i]>>(b-1))&1);
                if (++used==8) {
                    append_sample_byte(wire,byte);
                    byte=used=0;
                }
            }
        }
        out<<"\n@test\nfunction "<<id<<"():\n";
        if (payload) {
            const auto head=constructor.empty()?args:constructor+"("+args+")";
            std::vector<std::size_t> sizes;
            for (auto source:sources) sizes.push_back(declared_only?0:values[source]);
            emit_payload_test(out,name,head,wire,bits/8,sizes,declared_only);
            return;
        }
        out<<"    val expected = codec."<<name<<"("<<args<<")\n"
           <<"    val raw = b\""<<wire<<"\"\n"
           <<"    assert codec.encode_"<<name<<"(expected) == Some(raw)\n"
           <<"    assert codec.scan_"<<name<<"(raw + b\"!\") == Ok(Some((expected, "<<bits/8<<")))\n"
           <<"    assert codec.scan_"<<name<<"(raw[:"<<bits/8-1<<"]) == Ok(None)\n";
        if (frame) {
            auto n=values[*body];
            out<<"    val payload = b\""<<(n?"A":"")<<"\"\n"
               <<"    val packet = raw + payload\n"
               <<"    assert codec.frame_"<<name<<"(payload"<<other<<") == Some(packet)\n"
               <<"    assert codec.scan_frame_"<<name<<"(packet + b\"!\") == Ok(Some((expected, payload, "<<bits/8+n<<")))\n"
               <<"    assert codec.scan_frame_"<<name<<"(packet[:"<<bits/8+n-1<<"]) == Ok(None)\n";
        }
    };
    Values values(count);
    if (payload) {
        auto maximum=[&](std::size_t i){return UINT64_MAX>>(64-fields[i].type.bits);};
        emit("payload_empty",values);
        auto suffix=[&](std::size_t group) {
            return sources.size()==1?std::string{}:"_"+fields[group].name;
        };
        // Vary one source at a time instead of taking a Cartesian product.
        for (auto group:groups) {
            values[group]=maximum(group);
            emit("payload_declared_max"+suffix(group),values,false,true);
            if (groups.size()>1) {
                values[group]=1;
                emit("payload_only"+suffix(group),values);
            }
            values[group]=0;
        }
        for (std::size_t i=0;i<count;++i)
            values[i]=maximum(i) & UINT64_C(0xa5a5a5a5a5a5a5a5);
        for (auto group:groups) values[group]=1;
        emit("payload_one",values);
        bool changed=false;
        for (std::size_t i=0;i<groups.size();++i) {
            auto group=groups[i];
            if (maximum(group)>=3) {
                values[group]=i%2?2:3;
                changed=true;
            }
        }
        if (changed) emit("payload_binary",values);
        for (auto group:groups) values[group]=0;
        for (auto group:groups) {
            for (unsigned n:{255u,256u}) if (n<=maximum(group)) {
                values[group]=n;
                emit("payload_"+std::to_string(n)+suffix(group),values);
            }
            values[group]=0;
        }
    } else {
        emit("header_zero",values,body.has_value());
        for (std::size_t i=0;i<count;++i) {
            unsigned width=fields[i].type.bits;
            values[i]=std::uint64_t{1}<<(width-1);
            if (width>1) emit("header_high_"+fields[i].name,values);
            values[i]=UINT64_MAX>>(64-width);
            emit("header_max_"+fields[i].name,values);
            values[i]=0;
        }
        for (std::size_t i=0;i<count;++i) values[i]=UINT64_MAX>>(64-fields[i].type.bits);
        emit("header_full",values);
        if (body) {
            // Mix high and low bits across adjacent fields, even in a shared byte.
            for (auto& v:values) v&=UINT64_C(0xa5a5a5a5a5a5a5a5);
            values[*body]=1;
            emit("frame_one",values,true);
        }
    }
    if (!found) throw Diagnostic("E_ARGUMENT","unknown sample name; omit it to list all tests");
}
}
