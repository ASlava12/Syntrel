#pragma once
#include "prove_header_plan.hpp"

namespace lang {
// Partition the whole tag domain, including gaps between named cases.
// Each interval has one decoder outcome and one admissible encoder variant.
inline std::optional<HeaderProof> prepare_switch(hir::Program& program,const hir::StructureDefinition& decl,
                                                 const std::string& name,frontend::Limits limits) {
    const auto& layout=*decl.header_layout;
    const auto& fields=decl.fields;
    if (fields.size()!=2 || layout.signature) return {};
    const auto& tag=fields[0].type;
    const auto& head=layout.fields[0];
    const auto& body=layout.fields[1];
    const auto bits=body.length.bits;
    if (body.discriminator!=fields[0].name || body.cases.empty() || !bits || bits>32 || bits%8 ||
        tag.kind!=TypeKind::Unsigned || !tag.bits || tag.bits%8 || tag.bits>32 ||
        head.uleb128 || head.extended || head.prefix_int || head.when || body.when ||
        fields[1].type.kind!=TypeKind::Named) return {};
    auto ty=fields[1].type.nominal;
    auto key=program.namespaces?program.namespaces->lookup(ty,fields[1].span):ty;
    auto e=std::find_if(program.enums.begin(),program.enums.end(),[&](const auto& v){return v.name==key;});
    if (e==program.enums.end()) return {};
    for (const auto& v:e->variants) {
        if (v.fields.empty()) continue;
        const auto& t=v.fields.front().type;
        if (v.fields.size()!=1 || (t.kind!=TypeKind::Bytes && (!t.is_fixed_integer() || t.bits%8))) return {};
    }
    const auto width=(tag.bits+bits)/8;
    HeaderProof proof{{},width,decl.span,0,false,false,false,true,0,0,{width}};
    proof.switched=proof.positioned=true;
    auto root=[&](std::string label,std::string params,std::string clauses) {
        auto id="<prove:"+decl.name+":switch:"+std::to_string(proof.obligations.size())+">";
        emit_header_root(program,decl.span,limits,id,params,"Bytes",clauses);
        proof.obligations.emplace_back(id,label);
    };
    auto require=[](std::string test){return "    requires "+test+"\n";};
    auto scan=[&](std::string label,std::string pre,std::string expected) {
        root(label,"data: Bytes, start: UInt[64], budget: UInt[64]",pre+
             "    ensures scan_"+name+"(result, start, budget) == "+expected+"\n    return data\n");
    };
    const auto large="Err("+name+"ReadError.TooLarge)";
    const auto invalid="Err("+name+"ReadError.InvalidSize)";
    scan("invalid start",require("start > data.byte_length()"),"Err("+name+"ReadError.InvalidStart)");
    auto pre=require("start <= data.byte_length()");
    for (unsigned end:{unsigned(tag.bits/8),unsigned(width)}) {
        auto n=std::to_string(end);
        scan("prefix budget "+n,pre+require("budget < "+n),large);
        pre+=require("budget >= "+n);
        scan("short prefix "+n,pre+require("data.byte_length() < start + "+n),"Ok(None)");
        pre+=require("data.byte_length() >= start + "+n);
    }
    const std::string order=body.little?"le":"be";
    auto read=[](bool little,std::string type,std::string pos) {
        return "data.read_"+std::string(little?"le":"be")+"_at::["+type+"]("+pos+").value_or(0)";
    };
    const auto prefix=std::to_string(width),offset=std::to_string(tag.bits/8);
    const auto cursor="start + "+prefix;
    const auto code=read(head.little,tag.display(),"start");
    const auto len="("+read(body.little,"UInt["+std::to_string(bits)+"]","start + "+offset)+" as UInt[64])";
    const auto end=cursor+" + "+len;
    scan("payload budget",pre+require(len+" > budget - "+prefix),large);
    pre+=require(len+" <= budget - "+prefix);
    const auto max_length=std::to_string((UINT64_C(1)<<bits)-1);
    const auto max_tag=(UINT64_C(1)<<tag.bits)-1;
    auto interval=[&](std::uint64_t lo,std::uint64_t hi,const std::string& variant) {
        auto guard=[&](const std::string& x) {
            if (lo==hi) return require(x+" == "+std::to_string(lo));
            return require(x+" >= "+std::to_string(lo))+require(x+" <= "+std::to_string(hi));
        };
        for (const auto& v:e->variants) {
            // A named variant rejects both ranges outside its own tag.
            // Check the fallback once per interval, without a cross product.
            if (v.name!=variant && v.name!=body.fallback) continue;
            const bool unit=v.fields.empty();
            const auto* t=unit?nullptr:&v.fields.front().type;
            const bool blob=t && t->kind==TypeKind::Bytes;
            auto ctor=ty+"."+v.name;
            auto params="tag: "+tag.display()+(unit?"":", item: "+t->display());
            auto value=name+"(tag, "+ctor+(unit?"":"(item)")+")";
            auto encode="encode_"+name+"("+value+")";
            auto valid=guard("tag");
            auto reject=[&](std::string label,std::string condition) {
                root(label,params,condition+"    ensures "+encode+" == None\n    return b\"\"\n");
            };
            if (v.name!=variant) {
                reject(variant+" rejects "+v.name,valid);
                continue;
            }
            if (variant!=body.fallback) {
                if (lo) reject(variant+" lower tag",require("tag < "+std::to_string(lo)));
                if (hi<max_tag) reject(variant+" higher tag",require("tag > "+std::to_string(hi)));
            }
            auto size=std::to_string(unit?0:t->bits/8);
            auto raw=pre+guard(code);
            if (!blob) {
                if (!unit) scan(variant+" short length",raw+require(len+" < "+size),invalid);
                scan(variant+" excessive length",raw+require(len+" > "+size),invalid);
                raw+=require(len+" == "+size);
            }
            if (!unit) scan(variant+" incomplete",raw+require(end+" > data.byte_length()"),"Ok(None)");
            auto payload=unit?"":blob?"(data["+cursor+":"+end+"])":"("+read(body.little,t->display(),cursor)+")";
            scan(variant+" decoded",raw+require(end+" <= data.byte_length()"),
                 "Ok(Some(("+name+"("+code+", "+ctor+payload+"), "+end+")))");
            if (blob) {
                size="item.byte_length()";
                reject(variant+" length overflow",valid+require(size+" > "+max_length));
                valid+=require(size+" <= "+max_length);
            }
            auto content=unit?std::string{}:blob?"    ensures result["+prefix+":] == item\n":
                "    ensures result.read_"+order+"_at::["+t->display()+"]("+prefix+").value_or(0) == item\n";
            root(variant+" wire layout",params,valid+
                 "    ensures result.byte_length() == "+prefix+" + "+size+"\n"+
                 "    ensures result.read_"+(head.little?"le":"be")+"_at::["+tag.display()+"](0).value_or(0) == tag\n"+
                 "    ensures (result.read_"+order+"_at::[UInt["+std::to_string(bits)+"]]("+offset+").value_or(0) as UInt[64]) == "+size+"\n"+
                 content+
                 "    ensures scan_"+name+"(result) == Ok(Some(("+value+", result.byte_length())))\n"+
                 "    return "+encode+".value_or(b\"\")\n");
        }
    };
    std::uint64_t next=0;
    for (const auto& [code,variant]:body.cases) {
        if (next<code) interval(next,code-1,body.fallback);
        interval(code,code,variant);
        next=code+1;
    }
    if (next<=max_tag) interval(next,max_tag,body.fallback);
    return proof;
}
} // namespace lang
