#pragma once
#include "prove_header_plan.hpp"

namespace lang {
// Fixed integer records can supply both the tag and the declared length.
// A nested variant may also consume the rest of its declared region.
struct SwitchRecord {
    struct Member { std::string arg,read; unsigned bits; };
    std::map<std::string,Member> members;
    std::vector<std::size_t> stops;
    std::string params,value,decoded,checks,tail;
    std::size_t width=0;
};
inline std::optional<SwitchRecord> switch_record(const hir::Program& program,const hir::FieldDefinition& field,
                                                 std::size_t base,const std::string& end) {
    auto ty=field.type.nominal;
    auto key=program.namespaces?program.namespaces->lookup(ty,field.span):ty;
    auto d=std::find_if(program.structures.begin(),program.structures.end(),[&](const auto& v){return v.name==key;});
    if (d==program.structures.end() || !d->header_layout || d->header_layout->signature) return {};
    SwitchRecord r;
    r.value=r.decoded=ty+"(";
    std::size_t bits=0;
    for (std::size_t i=0;i<d->fields.size();++i) {
        const auto& f=d->fields[i];
        const auto& o=d->header_layout->fields.at(i);
        auto arg=std::string(base?"body":"head")+std::to_string(i);
        if (i) {r.value+=", ";r.decoded+=", ";r.params+=", ";}
        r.value+=arg;
        r.params+=arg+": "+f.type.display();
        if (o.rest && !end.empty() && i+1==d->fields.size() && f.type.kind==TypeKind::Bytes) {
            r.tail=arg;
            auto at=std::to_string(base+bits/8);
            r.decoded+="data[start + "+at+":"+end+"]";
            r.checks+="    ensures result["+at+":] == "+arg+"\n";
            continue;
        }
        if (!f.type.is_fixed_integer() || o.when || o.extended || o.prefix_int || o.uleb128 || o.length || o.count) return {};
        auto read=header_integer(f.type,o,f,bits,arg,"data",r.checks,
            [&](auto pos){return std::to_string(base+pos);},
            [&](auto pos){return "start + "+std::to_string(base+pos);},
            [&](auto pos){r.stops.push_back(pos);});
        if (f.type.kind==TypeKind::Unsigned) r.members.emplace(f.name,SwitchRecord::Member{arg,read,f.type.bits});
        r.decoded+=read;
        bits+=f.type.bits;
    }
    if (!bits || bits%8) return {};
    r.width=bits/8;
    r.value+=")";
    r.decoded+=")";
    return r;
}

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
    if (body.cases.empty() || body.when || fields[1].type.kind!=TypeKind::Named ||
        head.uleb128 || head.extended || head.prefix_int || head.when || head.length) return {};
    auto read=[](bool little,std::string type,std::string pos) {
        return "data.read_"+std::string(little?"le":"be")+"_at::["+type+"]("+pos+").value_or(0)";
    };
    const std::string order=body.little?"le":"be";
    unsigned bits=body.length.bits,tag_bits=tag.bits;
    SwitchRecord header;
    std::string code,len,tag_arg="tag",declared;
    if (tag.kind==TypeKind::Named) {
        const auto& n=body.length;
        if (!n || n.bits || n.offset || n.scale!=1 || !n.other.empty()) return {};
        auto record=switch_record(program,fields[0],0,"");
        if (!record) return {};
        header=std::move(*record);
        for (const auto& [key,member]:header.members) {
            auto path=fields[0].name+"."+key;
            if (path==body.discriminator) {
                code=member.read;
                tag_arg=member.arg;
                tag_bits=member.bits;
            }
            if (path==n.source) {
                bits=member.bits;
                len="("+member.read+" as UInt[64])";
                declared="("+member.arg+" as UInt[64])";
            }
        }
        if (code.empty() || declared.empty() || n.source==body.discriminator) return {};
    } else {
        if (body.discriminator!=fields[0].name || tag.kind!=TypeKind::Unsigned || bits%8 || tag_bits%8) return {};
        auto offset=std::to_string(tag_bits/8);
        code=read(head.little,tag.display(),"start");
        len="("+read(body.little,"UInt["+std::to_string(bits)+"]","start + "+offset)+" as UInt[64])";
        header.width=(tag_bits+bits)/8;
        header.stops={tag_bits/8,header.width};
        header.params="tag: "+tag.display();
        header.value="tag";
        header.decoded=code;
        header.checks="    ensures result.read_"+std::string(head.little?"le":"be")+"_at::["+tag.display()+"](0).value_or(0) == tag\n";
        declared="(result.read_"+order+"_at::[UInt["+std::to_string(bits)+"]]("+offset+").value_or(0) as UInt[64])";
    }
    if (!bits || bits>32 || !tag_bits || tag_bits>32 || body.cases.rbegin()->first>=(UINT64_C(1)<<tag_bits)) return {};
    const auto width=header.width;
    const auto prefix=std::to_string(width),cursor="start + "+prefix,end=cursor+" + "+len;
    const bool external=tag.kind==TypeKind::Named;
    auto ty=fields[1].type.nominal;
    auto key=program.namespaces?program.namespaces->lookup(ty,fields[1].span):ty;
    auto e=std::find_if(program.enums.begin(),program.enums.end(),[&](const auto& v){return v.name==key;});
    if (e==program.enums.end()) return {};
    std::map<std::string,SwitchRecord> records;
    for (const auto& v:e->variants) {
        if (v.fields.empty()) continue;
        const auto& t=v.fields.front().type;
        if (v.fields.size()!=1) return {};
        if (t.kind==TypeKind::Named) {
            auto record=switch_record(program,v.fields.front(),width,end);
            if (!record) return {};
            records.emplace(v.name,std::move(*record));
        } else if (t.kind!=TypeKind::Bytes && (!t.is_fixed_integer() || t.bits%8)) return {};
    }
    HeaderProof proof{{},width,decl.span,0,false,false,false,true,0,0,{width}};
    proof.switched=proof.positioned=true;
    proof.nested_switch=external || !records.empty();
    auto root=[&](std::string label,std::string params,std::string clauses) {
        auto id="<prove:"+decl.name+":switch:"+std::to_string(proof.obligations.size())+">";
        emit_header_root(program,decl.span,limits,id,params,"Bytes",clauses);
        proof.obligations.push_back({id,label,{"",decl.span}});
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
    for (auto end:header.stops) {
        auto n=std::to_string(end);
        scan("prefix budget "+n,pre+require("budget < "+n),large);
        pre+=require("budget >= "+n);
        scan("short prefix "+n,pre+require("data.byte_length() < start + "+n),"Ok(None)");
        pre+=require("data.byte_length() >= start + "+n);
    }
    scan("payload budget",pre+require(len+" > budget - "+prefix),large);
    pre+=require(len+" <= budget - "+prefix);
    const auto max_length=std::to_string((UINT64_C(1)<<bits)-1);
    const auto max_tag=(UINT64_C(1)<<tag_bits)-1;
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
            auto rec=records.contains(v.name)?&records.at(v.name):nullptr;
            auto params=header.params+(unit?"":rec?", "+rec->params:", item: "+t->display());
            auto value=name+"("+header.value+", "+ctor+(unit?"":rec?"("+rec->value+")":"(item)")+")";
            auto encode="encode_"+name+"("+value+")";
            auto valid=guard(tag_arg);
            auto reject=[&](std::string label,std::string condition) {
                root(label,params,condition+"    ensures "+encode+" == None\n    return b\"\"\n");
            };
            if (v.name!=variant) {
                reject(variant+" rejects "+v.name,valid);
                continue;
            }
            if (variant!=body.fallback) {
                if (lo) reject(variant+" lower tag",require(tag_arg+" < "+std::to_string(lo)));
                if (hi<max_tag) reject(variant+" higher tag",require(tag_arg+" > "+std::to_string(hi)));
            }
            auto size=std::to_string(unit?0:t->bits/8);
            auto raw=pre+guard(code);
            if (rec) {
                // A bounded nested scan starts only after the whole region is present.
                scan(variant+" incomplete",raw+require(end+" > data.byte_length()"),"Ok(None)");
                raw+=require(end+" <= data.byte_length()");
                for (auto stop:rec->stops) {
                    size=std::to_string(stop);
                    scan(variant+" short field "+size,raw+require(len+" < "+size),invalid);
                    raw+=require(len+" >= "+size);
                }
                if (rec->tail.empty()) {
                    scan(variant+" trailing bytes",raw+require(len+" > "+size),invalid);
                    raw+=require(len+" == "+size);
                } else {
                    size+=" + "+rec->tail+".byte_length()";
                    valid+=require(size+" <= "+std::to_string(INT64_MAX-1));
                }
            } else {
                if (!blob) {
                    if (!unit) scan(variant+" short length",raw+require(len+" < "+size),invalid);
                    scan(variant+" excessive length",raw+require(len+" > "+size),invalid);
                    raw+=require(len+" == "+size);
                }
                if (!unit) scan(variant+" incomplete",raw+require(end+" > data.byte_length()"),"Ok(None)");
                raw+=require(end+" <= data.byte_length()");
            }
            auto payload=unit?"":rec?"("+rec->decoded+")":blob?"(data["+cursor+":"+end+"])":"("+read(body.little,t->display(),cursor)+")";
            scan(variant+" decoded",raw,"Ok(Some(("+name+"("+header.decoded+", "+ctor+payload+"), "+end+")))");
            if (blob) size="item.byte_length()";
            if (external) {
                if (size!="0") reject(variant+" undersized declaration",valid+require(declared+" < "+size));
                reject(variant+" oversized declaration",valid+require(declared+" > "+size));
                valid+=require(declared+" == "+size);
            } else if (blob || (rec && !rec->tail.empty())) {
                reject(variant+" length overflow",valid+require(size+" > "+max_length));
                valid+=require(size+" <= "+max_length);
            }
            auto content=unit?std::string{}:rec?rec->checks:blob?"    ensures result["+prefix+":] == item\n":
                "    ensures result.read_"+order+"_at::["+t->display()+"]("+prefix+").value_or(0) == item\n";
            root(variant+" wire layout",params,valid+
                 "    ensures result.byte_length() == "+prefix+" + "+size+"\n"+
                 header.checks+"    ensures "+declared+" == "+size+"\n"+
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
