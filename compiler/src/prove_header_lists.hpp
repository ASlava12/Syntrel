#pragma once
#include "prove_header_plan.hpp"

namespace lang {
// A count in the fixed prefix, then an optional record containing its own
// count. Keep the two list origins distinct even for equal word types.
inline std::optional<HeaderProof> prepare_list_tail(hir::Program& program,const hir::StructureDefinition& d,
                                                   const std::string& name,frontend::Limits limits) {
    const auto& layout=*d.header_layout;
    if (layout.signature || d.fields.size()<4) return {};
    auto n=d.fields.size()-2;
    const auto& first=d.fields[n];
    const auto& tail=d.fields.back();
    const auto& a=layout.fields[n];
    const auto& b=layout.fields.back();
    if (!first.type.is_list() || !a.count || a.count.bits || a.count.offset ||
        a.count.scale!=1 || !a.count.other.empty() || !b.when || b.mask || b.length ||
        tail.type.type_arguments.size()!=1) return {};
    const auto& child=tail.type.type_arguments.front();
    if (child.kind!=TypeKind::Named) return {};
    auto key=program.namespaces?program.namespaces->lookup(child.nominal,tail.span):child.nominal;
    auto e=std::find_if(program.structures.begin(),program.structures.end(),[&](const auto& t){return t.name==key;});
    if (e==program.structures.end() || !e->header_layout || e->header_layout->signature || e->fields.size()!=2) return {};
    const auto& meta=e->fields.front();
    const auto& profile=e->header_layout->fields.front();
    const auto& last=e->fields.back();
    const auto& z=e->header_layout->fields.back();
    auto plain=[](const Type& t,const hir::HeaderField& o) {
        return t.is_fixed_integer() && !o.when && !o.extended && !o.uleb128 && !o.prefix_int &&
               !o.length && !o.count && !o.rest && !o.until;
    };
    if (!plain(meta.type,profile) || meta.type.bits%8 || !last.type.is_list() || !z.count.bits || z.count.bits>32) return {};
    const auto& x=first.type.sequence_element();
    const auto& y=last.type.sequence_element();
    if (!x.is_fixed_integer() || x.bits%8 || !y.is_fixed_integer() || y.bits%8) return {};
    std::string params,args,raw,checks,flag,count,raw_flag,raw_count;
    std::vector<std::size_t> stops;
    std::size_t bits=0;
    for (std::size_t i=0;i<n;++i) {
        const auto& f=d.fields[i];
        const auto& o=layout.fields[i];
        if (!plain(f.type,o)) return {};
        auto arg="h"+std::to_string(i);
        auto pos=[](auto j){return std::to_string(j);};
        auto read=header_integer(f.type,o,f,bits,arg,"data",checks,pos,pos,[&](auto j){stops.push_back(j);});
        bits+=f.type.bits;
        params+=arg+": "+f.type.display()+", ";
        args+=arg+", ";
        raw+=read+", ";
        if (f.name==b.when->first && f.type==Type::natural(1)) {flag=arg;raw_flag=read;}
        if (f.name==a.count.source && f.type.kind==TypeKind::Unsigned && f.type.bits<=32) {
            count="("+arg+" as UInt[64])";
            raw_count="("+read+" as UInt[64])";
        }
    }
    if (bits%8 || flag.empty() || count.empty() || a.count.source==b.when->first || b.when->second>1) return {};
    auto width=bits/8;
    HeaderProof proof{{},width,d.span,0,true,false,false,true,1,0,{width}};
    proof.list_tail=proof.counted=true;
    auto root=[&](std::string label,std::string inputs,std::string body) {
        auto id="<prove:"+d.name+":lists:"+std::to_string(proof.obligations.size())+">";
        emit_header_root(program,d.span,limits,id,inputs,"Bytes",body);
        proof.obligations.push_back({id,label,{"",d.span}});
    };
    auto req=[](std::string s){return "    requires "+s+"\n";};
    auto post=[](std::string s){return "    ensures "+s+"\n";};
    auto method=[](const Type& t,bool little){return std::string(little?".read_le_at::[":".read_be_at::[")+t.display()+"]";};
    const auto base=std::to_string(width),dx=std::to_string(x.bits/8),dy=std::to_string(y.bits/8);
    const auto head=std::to_string(meta.type.bits/8),size=std::to_string(z.count.bits/8);
    const auto limit=std::to_string((UINT64_C(1)<<z.count.bits)-1);
    params+="xs: "+first.type.display()+", profile: "+meta.type.display()+", ys: "+last.type.display();
    const auto after=base+" + xs.length() * "+dx;
    const auto begin=after+" + "+head+" + "+size;
    const auto count_method=method(Type::natural(z.count.bits),z.little);
    const auto some="Some("+child.nominal+"(profile, ys))";
    auto encode=[&](bool present){return "encode_"+name+"("+name+"("+args+"xs, "+(present?some:"None")+"))";};
    auto short_read=[&](std::string label,std::string& pre,const std::string& end) {
        root(label,"data: Bytes",pre+req("data.byte_length() < "+end)+
             post("scan_"+name+"(result) == Ok(None)")+"    return data\n");
        pre+=req("data.byte_length() >= "+end);
    };
    std::string prefix;
    for (auto k:stops) short_read("short prefix "+std::to_string(k),prefix,std::to_string(k));
    auto raw_after=base+" + "+raw_count+" * "+dx;
    short_read("short first list",prefix,raw_after);
    for (bool present:{false,true}) {
        auto label=std::string(present?"present: ":"absent: ");
        auto test=" == "+std::to_string(present?b.when->second:1-b.when->second);
        auto pre=req(flag+test);
        auto reject=[&](std::string reason,std::string condition,bool with_tail) {
            root(label+reason,params,pre+condition+post(encode(with_tail)+" == None")+"    return b\"\"\n");
        };
        reject("count mismatch",req("xs.length() != "+count),present);
        reject("count and presence mismatch",req("xs.length() != "+count),!present);
        pre+=req("xs.length() == "+count);
        reject("presence mismatch","",!present);
        auto record=name+"("+args+"xs, "+(present?some:"None")+")";
        auto length=after;
        auto wire=checks;
        if (present) {
            reject("count overflow",req("ys.length() > "+limit),true);
            pre+=req("ys.length() <= "+limit);
            length=begin+" + ys.length() * "+dy;
            wire+=post("result"+method(meta.type,profile.little)+"("+after+").value_or(0) == profile")+
                  post("(result"+count_method+"("+after+" + "+head+").value_or(0) as UInt[64]) == ys.length()");
        }
        auto write=[&](std::string reason,std::string goal,std::string extra="",bool indexed=false) {
            root(label+reason,params+(indexed?", i: UInt[64]":""),pre+extra+
                 post("result.byte_length() == "+length)+goal+"    return "+encode(present)+".value_or(b\"\")\n");
        };
        write("wire layout",wire);
        auto element=[&](std::string list,std::string at,std::string stride,std::string read) {
            auto word="result"+read+"("+at+" + i * "+stride+")";
            write(list+" element",post(word+".is_some()")+post(word+".value_or(0) == "+list+"[i]"),
                  req("i < "+list+".length()"),true);
        };
        element("xs",base,dx,method(x,a.little));
        if (present) element("ys",begin,dy,method(y,z.little));
        auto ok="Some(("+record+", result.byte_length()))";
        write("round trip",post("read_"+name+"(result) == "+ok));
        write("trailing byte",post("scan_"+name+"(result + b\"!\") == Ok("+ok+")"));
        write("exact budget",post("scan_"+name+"(result, 0, result.byte_length()) == Ok("+ok+")"));
        // A missing final byte can belong to the count itself or to a word.
        for (auto relation:{" == 0"," > 0"}) {
            auto split=req(std::string(present?"ys":"xs")+".length()"+relation);
            write("truncation",post("scan_"+name+"(result[:result.byte_length()-1]) == Ok(None)"),split);
            write("short budget",post("scan_"+name+"(result, 0, result.byte_length()-1) == Err("+name+"ReadError.TooLarge)"),split);
        }

        auto complete=prefix+req(raw_flag+test);
        auto end=raw_after;
        auto decoded="    val (v, next) = match read_"+name+"(data):\n        case Some(pair):\n            pair\n"
                     "        case None:\n            assert false\n            return data\n";
        auto items="v."+first.name;
        std::string body="    assert "+items+".length() == "+raw_count+"\n";
        // Keep the universal index independent for each list. The header
        // obligation below also covers the case when both lists are empty.
        auto element_read=[&](std::string access,std::string list,std::string count,std::string at,
                              std::string stride,bool little) {
            root(label+list+" decoded element","data: Bytes, i: UInt[64]",complete+
                 req("i < "+count)+decoded+access+
                 "    val pos = "+at+" + i * "+stride+"\n    assert "+
                 list+"[i]"+(little?".to_le_bytes()":".to_be_bytes()")+" == data[pos:pos + "+stride+"]\n"
                 "    return data\n");
        };
        if (present) {
            auto mid=raw_after+" + "+head;
            auto start=mid+" + "+size;
            short_read("short profile",complete,mid);
            short_read("short count",complete,start);
            auto words="(data"+count_method+"("+mid+").value_or(0) as UInt[64])";
            end=start+" + "+words+" * "+dy;
            short_read("short second list",complete,end);
            auto access="    val ext = match v."+tail.name+":\n        case Some(found):\n            found\n"
                        "        case None:\n            assert false\n            return data\n";
            body+=access;
            body+="    assert ext."+meta.name+" == data"+method(meta.type,profile.little)+"("+raw_after+").value_or(0)\n";
            body+="    assert ext."+last.name+".length() == "+words+"\n";
            element_read(access,"ext."+last.name,words,start,dy,z.little);
        }
        element_read("",items,raw_count,base,dx,a.little);
        body+="    assert next == "+end+"\n    assert v == "+name+"("+raw+items+", "+(present?"Some(ext)":"None")+")\n";
        root(label+"decoded lists","data: Bytes",complete+decoded+body+"    return data\n");
    }
    return proof;
}
} // namespace lang
