#pragma once
#include "prove_header_plan.hpp"

namespace lang {
// A packed selector bounds both a byte field and a sequence of tagged
// records (one magic byte, one length byte and a variable byte string).
// Enumerate only the selector. Flags, record contents, lengths, starting
// position and read budget remain independent symbolic inputs.
inline std::optional<HeaderProof> prepare_bounded_records(hir::Program& program,const hir::StructureDefinition& d,
                                                        const std::string& name,frontend::Limits limits) {
    const auto& layout=*d.header_layout;
    const auto& f=d.fields;
    const auto& o=layout.fields;
    if (layout.signature || f.size()!=5 || !o[0].frame_length || f[0].type!=Type::natural(16) ||
        f[2].type.kind!=TypeKind::Bytes || !f[3].type.is_list() || !o[4].when || o[4].mask ||
        f[4].type.type_arguments.size()!=1 || f[4].type.type_arguments[0]!=f[3].type.sequence_element()) return {};
    auto lookup=[&](const Type& type,const Span& at)->const hir::StructureDefinition* {
        if (type.kind!=TypeKind::Named || !type.type_arguments.empty()) return nullptr;
        auto id=program.namespaces?program.namespaces->lookup(type.nominal,at):type.nominal;
        for (const auto& record:program.structures)
            if (record.name==id && record.header_layout) return &record;
        return nullptr;
    };
    auto meta=lookup(f[1].type,f[1].span);
    auto item=lookup(f[3].type.sequence_element(),f[3].span);
    if (!meta || meta->fields.size()!=3 || meta->header_layout->signature ||
        !item || item->fields.size()!=1 || item->header_layout->signature!=1 ||
        item->fields[0].type.kind!=TypeKind::Bytes || item->header_layout->fields[0].length.bits!=8 ||
        item->binary_layout.size()<2 || !item->binary_layout[1].starts_with("magic ")) return {};
    auto simple=[](const hir::HeaderField& field) {
        return !field.extended && !field.until && !field.uleb128 && !field.rest && !field.prefix_int &&
               field.discriminator.empty() && !field.body_length;
    };
    for (unsigned i=0;i<5;++i)
        if (!simple(o[i]) || (i!=4 && o[i].when) || (i!=2 && o[i].length) ||
            (i!=3 && o[i].count) || (i!=0 && o[i].frame_length)) return {};
    for (const auto& field:meta->header_layout->fields)
        if (!simple(field) || field.length || field.count || field.when || field.frame_length) return {};
    const auto& flags=meta->fields[0].type;
    const auto& count=meta->fields[1].type;
    const auto selector=f[1].name+"."+meta->fields[1].name;
    auto direct=[&](const hir::HeaderSize& size) {
        return size.source==selector && !size.bits && size.scale==1 && !size.offset && size.other.empty();
    };
    if (count.kind!=TypeKind::Unsigned || !count.bits || count.bits>2 ||
        flags!=Type::natural(8-count.bits) || !direct(o[2].length) || !direct(o[3].count) ||
        o[4].when->first!=selector || o[4].when->second>=(1u<<count.bits)) return {};
    auto code=meta->fields[2].type;
    if (code.is_array() && !code.nominal.empty()) {
        auto signatures=hir::prepare(program,{limits.numeric,limits.nesting}).signatures;
        auto ctor=signatures.find(meta->name);
        if (ctor==signatures.end() || ctor->second.parameters.size()!=3) return {};
        code=ctor->second.parameters[2];
    }
    if (!code.is_array() || code.sequence_element()!=Type::natural(8) || !code.extent || code.extent>4096) return {};
    const auto fixed=3+code.extent;
    const auto mask=(1u<<count.bits)-1;
    const auto magic=item->binary_layout[1].substr(6);
    const auto meta_name=f[1].type.nominal,item_name=f[3].type.sequence_element().nominal;
    const auto order=std::string(o[0].little?"le":"be");
    HeaderProof proof{{},fixed,d.span,0,false,false,false,true,1,0,{fixed}};
    proof.bounded_records=proof.positioned=proof.framed=true;
    // A textual expansion duplicates the entire previous cursor twice
    // per record. Pass it once to a private, independently checked helper.
    // Bind only calls in these generated roots, never user declarations.
    std::string alias="proof_record_end";
    while (alias==name || alias==meta_name || alias==item_name) alias+="_";
    const auto step="<prove:"+d.name+":next>";
    emit_header_root(program,d.span,limits,step,"raw: Bytes, start: UInt[64], pos: UInt[64]","UInt[64]",
                     "    return pos + 2 + (raw[start + pos + 1] as UInt[64])\n");
    auto root=[&](std::string label,const std::string& params,const std::string& body) {
        auto id="<prove:"+d.name+":bounded:"+std::to_string(proof.obligations.size())+">";
        emit_header_root(program,d.span,limits,id,params,"Bytes",body);
        auto& fn=program.functions.back();
        auto bind=[&](auto& self,hir::Expr& expr)->void {
            if (expr.kind==hir::ExprKind::Call && expr.name==alias) expr.name=step;
            for (auto& arg:expr.args) self(self,arg);
        };
        for (auto& clause:fn.preconditions) bind(bind,clause.condition);
        for (auto& stmt:fn.body) for (auto& expr:stmt.expressions) bind(bind,expr);
        proof.obligations.push_back({id,std::move(label),{"",d.span}});
    };
    auto req=[](const std::string& test){return "    requires "+test+"\n";};
    auto check=[](const std::string& test){return "    assert "+test+"\n";};
    const auto scan="scan_"+name+"(raw, start, budget)";
    auto raw=[&](std::string label,const std::string& pre,const std::string& result) {
        root(label,"raw: Bytes, start: UInt[64], budget: UInt[64]",pre+check(scan+" == "+result)+"    return raw\n");
    };
    const auto large="Err("+name+"ReadError.TooLarge)";
    const auto bad="Err("+name+"ReadError.BadMagic)";
    raw("invalid start",req("start > raw.byte_length()"),"Err("+name+"ReadError.InvalidStart)");
    auto prefix=req("start <= raw.byte_length()");
    auto available=prefix;
    // Advance the independent model one atomic read at a time. An absent
    // byte and an exhausted budget can coincide, so preserve precedence.
    auto room=[&](const std::string& label,std::string& pre,const std::string& end,bool input=true,bool prepaid=false) {
        if (!prepaid) {
            raw(label+" budget",pre+req("budget < "+end),large);
            pre+=req("budget >= "+end);
        }
        if (!input) return;
        raw(label+" truncation",pre+req("raw.byte_length() - start < "+end),"Ok(None)");
        available+=req("raw.byte_length() - start >= "+end);
        pre+=req("raw.byte_length() - start >= "+end);
    };
    room("total",prefix,"2");
    room("packed metadata",prefix,"3");
    room("code",prefix,std::to_string(fixed));
    const auto fixed_input=available;
    for (unsigned n=0;n<=mask;++n) {
        const auto digit=std::to_string(n),label="count "+digit+" ";
        const bool present=n==o[4].when->second;
        const unsigned records=n+unsigned(present);
        auto selected=req("(raw[start + 2] & "+std::to_string(mask)+") == "+digit);
        auto pre=prefix+selected;
        available=fixed_input+selected;
        auto pos=std::to_string(fixed+n);
        if (n) {
            room(label+"data",pre,pos);
            // Counted variable records must each consume at least one byte.
            room(label+"minimum list size",pre,std::to_string(fixed+2*n),false);
        }
        std::string rows,extra="None";
        for (unsigned j=0;j<records;++j) {
            auto field=label+"record "+std::to_string(j)+" ";
            auto tag="raw[start + "+pos+":start + "+pos+" + 1]";
            room(field+"magic",pre,pos+" + 1",true,!j && n>=1);
            raw(field+"signature",pre+req(tag+" != "+magic),bad);
            pre+=req(tag+" == "+magic);
            available+=req(tag+" == "+magic);
            auto first=pos+" + 2";
            room(field+"length",pre,first,true,!j && n>=2);
            pos=alias+"(raw, start, "+pos+")";
            room(field+"name",pre,pos);
            auto value=item_name+"(raw[start + "+first+":start + "+pos+"])";
            if (j<n) rows+=(j?", ":"")+value;
            else extra="Some("+value+")";
        }
        const auto total="raw.read_"+order+"_at::[UInt[16]](start).value_or(0)";
        auto flag="(raw[start + 2] >> "+std::to_string(count.bits)+").try_as::["+flags.display()+"]().ok().value_or(0)";
        auto metadata=meta_name+"("+flag+", "+digit+", raw[start + 3:start + "+std::to_string(fixed)+
                      "].to_array("+std::to_string(code.extent)+").value_or(array.fill(0)))";
        auto expected=name+"("+total+", "+metadata+", raw[start + "+std::to_string(fixed)+":start + "+
                      std::to_string(fixed+n)+"], ["+rows+"], "+extra+")";
        raw(label+"decoded fields",pre,"Ok(Some(("+expected+", start + "+pos+")))");

        // The frame reader budgets only the body. Its size comes from
        // the wire, so even a complete header can declare an invalid end.
        auto frame_scan="scan_frame_"+name+"(raw, start, body_limit)";
        auto framed=[&](std::string reason,const std::string& condition,const std::string& outcome) {
            root(label+reason,"raw: Bytes, start: UInt[64], body_limit: UInt[64]",
                 available+condition+check(frame_scan+" == "+outcome)+"    return raw\n");
        };
        auto declared="("+total+" as UInt[64])";
        auto body_size=declared+" - ("+pos+")";
        framed("invalid total",req(declared+" < "+pos),"Err("+name+"ReadError.InvalidSize)");
        auto complete=req(declared+" >= "+pos);
        framed("body budget",complete+req("body_limit < "+body_size),large);
        complete+=req("body_limit >= "+body_size);
        framed("short frame",complete+req("raw.byte_length() - start < "+declared),"Ok(None)");
        framed("complete frame",complete+req("raw.byte_length() - start >= "+declared),
               "Ok(Some(("+expected+", raw[start + "+pos+":start + "+declared+"], start + "+declared+")))");

        // Construct the exact list for each selector. The byte fields have
        // independent symbolic lengths, including the conditional last one.
        std::string params="flags: "+flags.display()+", code: "+code.display()+", data: Bytes";
        std::string fields,valid=req("data.byte_length() == "+digit);
        std::string optional="None",size=std::to_string(fixed+n+2*records);
        std::string space=std::to_string(65535-fixed-n-2*records);
        std::string wire=check("encoded.read_"+order+"_at::[UInt[16]](0) == Some(total)")+
            check("(encoded[2] & "+std::to_string(mask)+") == "+digit)+
            check("(encoded[2] >> "+std::to_string(count.bits)+") == (flags as UInt[8])")+
            check("encoded[3:"+std::to_string(fixed)+"] == code.to_bytes()")+
            check("encoded["+std::to_string(fixed)+":"+std::to_string(fixed+n)+"] == data");
        auto cursor=std::to_string(fixed+n);
        for (unsigned j=0;j<records;++j) {
            auto arg="part"+std::to_string(j);
            auto value=item_name+"("+arg+")";
            auto length=arg+".byte_length()";
            params+=", "+arg+": Bytes";
            if (j<n) fields+=(j?", ":"")+value;
            else optional="Some("+value+")";
            valid+=req(length+" <= 255");
            size+=" + "+length;
            space+=" - "+length;
            wire+=check("encoded["+cursor+":"+cursor+" + 1] == "+magic)+
                  check("(encoded["+cursor+" + 1] as UInt[64]) == "+length);
            cursor+=" + 2";
            wire+=check("encoded["+cursor+":"+cursor+" + "+length+"] == "+arg);
            cursor+=" + "+length;
        }
        auto setup="    val metadata = "+meta_name+"(flags, "+digit+", code)\n"
                   "    val rows: List["+item_name+"] = ["+fields+"]\n"
                   "    val extra: Option["+item_name+"] = "+optional+"\n";
        const std::string args="metadata, data, rows, extra";
        const auto msg=name+"(total, "+args+")";
        root(label+"wire layout",params+", total: UInt[16]",valid+setup+
             "    val value = "+msg+"\n"
             "    val encoded = encode_"+name+"(value).value_or(b\"\")\n"+
             check("encoded.byte_length() == "+size)+wire+
             check("scan_"+name+"(encoded + b\"!\") == Ok(Some((value, encoded.byte_length())))")+
             "    return encoded\n");
        auto frame="frame_"+name+"(body, "+args+")";
        root(label+"frame",params+", body: Bytes",valid+req("body.byte_length() <= "+space)+setup+
             "    val encoded = "+frame+".value_or(b\"\")\n"
             "    val end = encoded.byte_length()\n"+check("end == "+size+" + body.byte_length()")+
             "    val total = end.try_as::[UInt[16]]().ok().value_or(0)\n"+
             check("scan_frame_"+name+"(encoded + b\"!\", 0, body.byte_length()) == Ok(Some(("+msg+", body, end)))")+
             "    if body.byte_length() > 0:\n"
             "        assert scan_frame_"+name+"(encoded[:end - 1]) == Ok(None)\n"
             "        assert scan_frame_"+name+"(encoded, 0, body.byte_length() - 1) == "+large+"\n"
             "    return encoded\n");
        root(label+"frame length overflow",params+", body: Bytes",valid+req("body.byte_length() <= 65535")+
             req("body.byte_length() > "+space)+setup+check(frame+" == None")+"    return body\n");
        root(label+"body length overflow",params+", body: Bytes",valid+req("body.byte_length() > 65535")+
             setup+check(frame+" == None")+"    return body\n");
        auto reject=[&](std::string reason,std::string condition,const std::string& members) {
            root(label+reason,params,condition+setup+check("encode_"+name+"("+name+"(0, "+members+")) == None")+
                 "    return data\n");
        };
        reject("payload mismatch",req("data.byte_length() != "+digit),args);
        reject("presence mismatch",valid,"metadata, data, rows, "+
               (present?std::string("None"):"Some("+item_name+"(b\"\"))"));
        reject("extra list item",valid,"metadata, data, ["+fields+(n?", ":"")+item_name+"(b\"\")], extra");
        if (n) reject("empty list",valid,"metadata, data, [], extra");
        auto prior=req("data.byte_length() == "+digit);
        for (unsigned j=0;j<records;++j) {
            auto length="part"+std::to_string(j)+".byte_length()";
            reject("record "+std::to_string(j)+" length overflow",prior+req(length+" > 255"),args);
            prior+=req(length+" <= 255");
        }
    }
    return proof;
}
}
