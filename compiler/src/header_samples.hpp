#pragma once
#include "binary_bound.hpp"
#include <ostream>

namespace lang {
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
        return Diagnostic("E_ARGUMENT","samples supports fixed big-endian UInt fields up to 64 bits and optional @body_length",span);
    };
    const auto& layout=*decl->header_layout;
    const auto& fields=decl->fields;
    if (layout.signature || !decl->invariants.empty()) throw unsupported(decl->span);
    std::size_t bits=0;
    std::optional<std::size_t> body;
    for (std::size_t i=0;i<fields.size();++i) {
        const auto& f=fields[i];
        const auto& o=layout.fields.at(i);
        if (f.type.kind!=TypeKind::Unsigned || !f.type.bits || f.type.bits>64 || f.module_only ||
            o.little || o.extended || o.until || o.uleb128 || o.rest || o.prefix_int || o.frame_length ||
            o.length || o.count || o.mask || o.when || !o.discriminator.empty()) throw unsupported(f.span);
        bits+=f.type.bits;
        if (o.body_length) body=i;
    }
    if (!bits || bits%8) throw unsupported(decl->span);
    bool found=false;
    using Values=std::vector<std::uint64_t>;
    auto emit=[&](const std::string& id,const Values& values,bool frame=false) {
        if (selected && *selected!=id) return;
        if (!found) out<<"import "<<module<<" as codec\n";
        found=true;
        std::string args,other,wire;
        unsigned byte=0,used=0;
        constexpr char hex[]="0123456789abcdef";
        for (std::size_t i=0;i<fields.size();++i) {
            const auto v=std::to_string(values[i]);
            if (i) args+=", ";
            args+=v;
            if (frame && i!=body) other+=", "+v;
            for (unsigned b=fields[i].type.bits;b;--b) {
                byte=byte*2+((values[i]>>(b-1))&1);
                if (++used==8) {
                    wire+="\\x";
                    wire+=hex[byte>>4];
                    wire+=hex[byte&15];
                    byte=used=0;
                }
            }
        }
        out<<"\n@test\nfunction "<<id<<"():\n"
           <<"    val expected = codec."<<name<<"("<<args<<")\n"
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
    Values values(fields.size());
    emit("header_zero",values,body.has_value());
    for (std::size_t i=0;i<fields.size();++i) {
        unsigned width=fields[i].type.bits;
        values[i]=std::uint64_t{1}<<(width-1);
        if (width>1) emit("header_high_"+fields[i].name,values);
        values[i]=UINT64_MAX>>(64-width);
        emit("header_max_"+fields[i].name,values);
        values[i]=0;
    }
    for (std::size_t i=0;i<fields.size();++i) values[i]=UINT64_MAX>>(64-fields[i].type.bits);
    emit("header_full",values);
    if (body) {
        // Mix high and low bits across adjacent fields, even in a shared byte.
        for (auto& v:values) v&=UINT64_C(0xa5a5a5a5a5a5a5a5);
        values[*body]=1;
        emit("frame_one",values,true);
    }
    if (!found) throw Diagnostic("E_ARGUMENT","unknown sample name; omit it to list all tests");
}
}
