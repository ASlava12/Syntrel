#pragma once
#include "binary_bound.hpp"
#include "lang/frontend.hpp"

namespace lang {
struct ChildRecord {
    std::string name,identity;
    unsigned flag_bits;
};
struct ChildCalls {
    std::string callee;
    std::vector<std::string> descriptions;
};

// A prefix index followed by a conditional name and a mandatory value.
// Both use the same local prefix record, verified independently below.
inline std::optional<ChildRecord> paired_fields(const hir::Program& program,const hir::StructureDefinition& parent) {
    const auto& layout=*parent.header_layout;
    const auto& f=parent.fields;
    const auto& o=layout.fields;
    if (f.size()!=4 || layout.signature || f[0].type.kind!=TypeKind::Unsigned ||
        !f[0].type.bits || f[0].type.bits>6 || o[0].extended || o[0].uleb128 || o[0].prefix_int ||
        !o[1].prefix_int || f[1].type!=Type::natural(64) ||
        !o[2].when || o[2].mask || o[2].length || o[2].when->first!=f[1].name || o[2].when->second ||
        f[2].type.type_arguments.size()!=1 || f[2].type.type_arguments.front()!=f[3].type ||
        f[3].type.kind!=TypeKind::Named || o[3].when || o[3].length) return {};
    auto name=f[3].type.nominal;
    auto key=program.namespaces?program.namespaces->lookup(name,f[3].span):name;
    for (const auto& decl:program.structures) {
        if (decl.name!=key || decl.span.file!=parent.span.file || !decl.header_layout ||
            decl.header_layout->signature || decl.fields.size()!=3) continue;
        const auto& a=decl.fields;
        const auto& fields=decl.header_layout->fields;
        auto& n=fields[2].length;
        if (a[0].type.kind==TypeKind::Unsigned && a[0].type.bits && a[0].type.bits<8 &&
            fields[1].prefix_int && a[1].type==Type::natural(64) &&
            a[2].type.kind==TypeKind::Bytes && n && n.source==a[1].name &&
            !n.offset && n.other.empty() && n.scale==1)
            return ChildRecord{name,key,a[0].type.bits};
    }
    return {};
}

// Treat child output as independent of its inputs. This is stronger than
// using a particular encoding, and keeps the number of cases linear.
struct PairInputs {
    std::string params,key,value;
    explicit PairInputs(const ChildRecord& child) {
        auto record=[&](std::string id) {
            params+=", "+id+"_tag: UInt["+std::to_string(child.flag_bits)+"], "+id+"_size: UInt[64], "+id+"_data: Bytes";
            return child.name+"("+id+"_tag, "+id+"_size, "+id+"_data)";
        };
        key=record("first");
        value=record("last");
    }
};

inline void paired_encoding(const ChildRecord& child,unsigned form,const std::string& name,
                            const std::string& args,const std::string& checks,const std::string& size,
                            const std::string& index,const auto& root) {
    PairInputs fields(child);
    for (bool present:{false,true}) {
        if (form && present) continue; // Saturated prefix implies a positive index.
        const auto guard=form?std::string{}:"    requires "+index+(present?" == 0\n":" > 0\n");
        auto encode=[&](bool with_key) {
            return "encode_"+name+"("+name+"("+args+", "+(with_key?"Some("+fields.key+")":"None")+
                ", "+fields.value+"))";
        };
        auto reject=[&](std::string label,bool with_key,const std::vector<std::string>& calls) {
            root(label,guard+"    ensures "+encode(with_key)+" == None\n    return b\"\"\n",
                 false,false,fields.params+", first_wire: Bytes",calls);
        };
        reject("wrong name presence",!present,{});
        std::vector<std::string> calls;
        auto at=size;
        std::string pre=guard,layout=checks;
        if (present) {
            reject("name rejected",true,{fields.key+", None"});
            calls.push_back(fields.key+", Some(first_wire)");
            at+=" + first_wire.byte_length()";
            layout+="    ensures result["+size+":"+at+"] == first_wire\n";
        }
        auto failed=calls;
        failed.push_back(fields.value+", None");
        reject("value rejected",present,failed);
        calls.push_back(fields.value+", Some(last_wire)");
        pre+="    requires "+at+" + last_wire.byte_length() <= "+std::to_string(INT64_MAX-1)+"\n";
        root("child byte order",pre+"    ensures result.byte_length() == "+at+" + last_wire.byte_length()\n"+
             layout+"    ensures result["+at+":] == last_wire\n    return "+encode(present)+".value_or(b\"\")\n",
             false,false,fields.params+", first_wire: Bytes, last_wire: Bytes",calls);
    }
}

inline void paired_reading(const ChildRecord& child,unsigned form,const std::string& name,
                           const std::string& args,const std::string& index,const std::string& complete,
                           const std::string& input,const std::string& start,const std::string& budget,
                           const std::string& end,const auto& root) {
    PairInputs fields(child);
    fields.params+=", first_end: UInt[64], last_end: UInt[64], error_at: UInt[64]";
    for (bool present:{false,true}) {
        if (form && present) continue;
        auto pre=complete;
        if (!form) pre+="    requires "+index+(present?" == 0\n":" > 0\n");
        std::vector<std::string> calls;
        auto check=[&](std::string label,const std::string& expected) {
            root(label,pre+"    ensures scan_"+name+"(result, "+start+", "+budget+") == "+expected+
                 "\n    return "+input+"\n",true,false,fields.params,calls);
        };
        auto cursor=end;
        auto consume=[&](const std::string& label,const std::string& record,const std::string& next) {
            auto call=input+", "+cursor+", "+budget+" - ("+cursor+" - "+start+"), ";
            calls.push_back(call+"Ok(None)");
            check(label+" incomplete","Ok(None)");
            for (std::string error:{"InvalidStart","TooLarge","BadMagic","InvalidUtf8(error_at)","InvalidSize"}) {
                calls.back()=call+"Err("+child.name+"ReadError."+error+")";
                check(label+" "+error,"Err("+name+"ReadError."+error+")");
            }
            // Success consumes at least the prefix and stays inside the
            // caller's buffer and budget, as verified for the child.
            pre+="    requires "+next+" > "+cursor+"\n    requires "+next+" <= "+input+".byte_length()\n"+
                 "    requires "+next+" - "+start+" <= "+budget+"\n";
            calls.back()=call+"Ok(Some(("+record+", "+next+")))";
            cursor=next;
        };
        if (present) consume("name",fields.key,"first_end");
        consume("value",fields.value,"last_end");
        check("child fields and final cursor","Ok(Some(("+name+"("+args+", "+
              (present?"Some("+fields.key+")":"None")+", "+fields.value+"), last_end)))");
    }
}

} // namespace lang
