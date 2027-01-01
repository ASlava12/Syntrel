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
                              const std::string& wire,std::size_t prefix_size,std::optional<std::string_view> data) {
    const auto make="codec."+name+"("+head+", ";
    const auto scan="codec.scan_"+name;
    const auto encode="codec.encode_"+name;
    const auto large="Err(codec."+name+"ReadError.TooLarge)";
    out<<"    val prefix = b\""<<wire<<"\"\n";
    if (!data) {
        // Check the announced size without ever allocating that many bytes.
        out<<"    assert "<<encode<<"("<<make<<"b\"\")) == None\n"
           <<"    assert "<<scan<<"(prefix, 0, "<<prefix_size<<") == "<<large<<"\n";
        return;
    }
    const auto end=prefix_size+data->size();
    std::string literal;
    for (unsigned char c:*data) append_sample_byte(literal,c);
    out<<"    val data = b\""<<literal<<"\"\n"
       <<"    val expected = "<<make<<"data)\n"
       <<"    val raw = prefix + data\n"
       <<"    assert "<<encode<<"(expected) == Some(raw)\n"
       <<"    assert "<<encode<<"("<<make<<"data + b\"!\")) == None\n";
    if (!data->empty())
        out<<"    assert "<<encode<<"("<<make<<"data[:"<<data->size()-1<<"])) == None\n";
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
        return Diagnostic("E_ARGUMENT","samples expects fixed big-endian UInt fields up to 64 bits, optionally followed by @length(field) Bytes",span);
    };
    auto plain=[](const hir::HeaderField& o) {
        return !o.little && !o.extended && !o.until && !o.uleb128 && !o.rest && !o.prefix_int &&
               !o.frame_length && !o.count && !o.mask && !o.when && o.discriminator.empty();
    };
    if (decl->header_layout->signature || !decl->invariants.empty() || decl->fields.empty())
        throw unsupported(decl->span);

    // A final byte string can refer to an earlier integer directly or through
    // the fixed prefix record. Resolve the reference before producing output.
    auto prefix=decl;
    std::size_t count=decl->fields.size();
    std::string path,constructor;
    const auto& last=decl->fields.back();
    const auto& tail=decl->header_layout->fields.back();
    const bool payload=last.type.kind==TypeKind::Bytes;
    if (payload) {
        const auto& len=tail.length;
        if (!plain(tail) || last.module_only || len.source.empty() || len.bits || len.offset ||
            len.scale!=1 || !len.other.empty() || len.subtract || tail.body_length) throw unsupported(last.span);
        --count;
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
        if (payload ? tail.length.source==path+f.name : o.body_length) body=i;
    }
    if (!bits || bits%8 || (payload && !body)) throw unsupported(decl->span);
    bool found=false;
    using Values=std::vector<std::uint64_t>;
    auto emit=[&](const std::string& id,const Values& values,bool frame=false,
                  std::optional<std::string_view> data=std::nullopt) {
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
            emit_payload_test(out,name,head,wire,bits/8,data);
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
        const auto maximum=UINT64_MAX>>(64-fields[*body].type.bits);
        auto packet=[&](const std::string& id,std::string_view bytes) {
            if (bytes.size()>maximum) return;
            values[*body]=bytes.size();
            emit(id,values,false,bytes);
        };
        packet("payload_empty","");
        values[*body]=maximum;
        emit("payload_declared_max",values);
        for (std::size_t i=0;i<count;++i)
            values[i]=(UINT64_MAX>>(64-fields[i].type.bits)) & UINT64_C(0xa5a5a5a5a5a5a5a5);
        packet("payload_one","A");
        packet("payload_binary",std::string_view("\x00\xff!",3));
        if (maximum>=255) {
            std::string bytes;
            for (unsigned i=0;i<256;++i) bytes+=static_cast<char>(i);
            packet("payload_255",std::string_view(bytes).substr(0,255));
            packet("payload_256",bytes);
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
