#include "mobile.hpp"
#include <algorithm>
#include <climits>
#include <sstream>

namespace lang::detail {
namespace {
// Even empty rows need a host array. Bound the total number of nested
// slots separately from the packed bytes, using the list runtime policy.
constexpr auto nested_slots=ExecutionLimits{}.list_live_bytes/list_logical_slot_base_charge;

const Type& innermost(const Type& type) {
    auto* current=&type;
    while (current->is_collection()) current=&current->elements[0];
    return *current;
}

struct BindingType {
    std::string c,java;
    const char* buffer; // ByteBuffer accessor suffix
    unsigned bytes; // minimum encoded width, including any length prefix
};

struct Item {
    const Type* type;
    BindingType binding;
};

struct Items {
    std::string module;
    std::vector<Item> entries;
};

BindingType row_type(const Type& type,Items* items);
BindingType binding_type(const Type& type,Items* items=nullptr) {
    switch (type.kind) {
    case TypeKind::List:
    case TypeKind::Array: {
        const auto& item=type.elements[0];
        if (type.extent>default_list_elements) return {};
        const auto element=row_type(item,items);
        if (!element.bytes) return {};
        if (type.is_array() && type.extent>ExecutionLimits{}.list_live_bytes/element.bytes) return {};
        const auto size=type.is_list()?8u:std::max(1u,type.extent*element.bytes);
        return {"NSArray<"+(item.is_product() || item.is_blob() || item.is_collection()?element.c:"NSNumber *")+"> *",element.java+"[]",nullptr,size};
    }
    case TypeKind::Text: return {"NSString *","java.lang.String",nullptr,8};
    case TypeKind::Bytes: return {"NSData *","byte[]",nullptr,8};
    case TypeKind::Bool: return {"bool","boolean","",1};
    case TypeKind::Signed:
        switch (type.bits) {
        case 8: return {"int8_t","byte","",1};
        case 16: return {"int16_t","short","Short",2};
        case 32: return {"int32_t","int","Int",4};
        case 64: return {"int64_t","long","Long",8};
        }
        break;
    case TypeKind::Unsigned:
        switch (type.bits) {
        case 8: return {"uint8_t","int","",1};
        case 16: return {"uint16_t","int","Short",2};
        case 32: return {"uint32_t","long","Int",4};
        case 64: return {"uint64_t","java.math.BigInteger","Long",8};
        }
        break;
    case TypeKind::Float:
        if (type.bits==32) return {"float","float","Float",4};
        if (type.bits==64) return {"double","double","Double",8};
        break;
    default: break;
    }
    return {};
}

bool tagged(const Type& type) {
    return type.kind==TypeKind::Tuple && type.elements.size()==2 &&
           type.elements[0].kind==TypeKind::Unsigned && type.elements[0].bits==8 &&
           type.elements[1].is_blob();
}

struct Member {
    const Type* type;
    std::string name;
};

// Verified MIR already orders records by name and structs by declaration.
// Keep paths separate from runtime properties and host-language keywords.
bool flatten(const Type& type,const std::string& path,std::vector<Member>& fields,bool validate=true) {
    if (type.is_product()) {
        if (type.elements.empty()) return false;
        for (size_t i=0;i<type.elements.size();++i) {
            const auto part=type.is_tuple()?std::to_string(i):type.fields[i];
            if (part.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")
                !=std::string::npos) return false;
            if (!flatten(type.elements[i],path+"_"+part,fields,validate)) return false;
        }
        return true;
    }
    if (fields.size()>=255 || (validate && !binding_type(type).bytes)) return false;
    std::string name=path;
    // A nested a.b and a literal a_b can otherwise shadow one another.
    while (std::ranges::any_of(fields,[&](const Member& member){ return member.name==name; }))
        name+="_";
    fields.push_back({&type,std::move(name)});
    return true;
}

std::vector<Member> columns(const Type& type) {
    std::vector<Member> fields;
    // row_type validates each leaf once, including any nested collection.
    if (!flatten(type,"field",fields,false)) return {};
    return fields;
}

// Use a local registry per generated library. A validation pass without
// a registry only needs the encoded stride, never the host class names.
BindingType row_type(const Type& type,Items* items) {
    if (!type.is_product()) return binding_type(type,items);
    if (items) for (const auto& entry:items->entries)
        if (*entry.type==type) return entry.binding;
    unsigned bytes=0,slots=1; // JVM constructor receiver
    for (const auto& field:columns(type)) {
        const auto leaf=binding_type(*field.type);
        if (!leaf.bytes || leaf.bytes>ExecutionLimits{}.list_live_bytes-bytes) return {};
        slots+=leaf.java=="long" || leaf.java=="double"?2:1;
        if (slots>255) return {};
        bytes+=leaf.bytes;
    }
    BindingType result{"","",nullptr,bytes};
    if (items && bytes) {
        const auto index=items->entries.size();
        auto name=index?"Item"+std::to_string(index+1):std::string("Item");
        if (name==items->module) name="Row"+name;
        result.c="SYN"+items->module+name+" *";
        result.java=name;
        items->entries.push_back({&type,result});
        // Reserve descendants in the same order on both platforms, before
        // emitting any class declarations or visiting the next argument.
        for (const auto& field:columns(type))
            if (field.type->is_collection()) binding_type(*field.type,items);
    }
    return result;
}

bool contains_text(const Type& type) {
    const auto& leaf=innermost(type);
    if (!leaf.is_product()) return leaf.kind==TypeKind::Text;
    for (const auto& member:columns(leaf))
        if (contains_text(*member.type)) return true;
    return false;
}

std::vector<Member> parameters(const NativeEntry& abi) {
    std::vector<Member> fields;
    for (size_t i=0;i<abi.parameters.size();++i)
        if (!flatten(abi.parameters[i],"a"+std::to_string(i),fields)) return {};
    return fields;
}

// The packed entry reports the minimum capacity. A sum needs room for
// its largest alternative, including the inner tag of a named error.
struct ReturnLayout {
    const Type* value{};
    const Type* error{};
    const Type* cases{};
    bool option{},result{},tag{};
    std::vector<Member> fields;
    unsigned minimum{},capacity{},blobs{},lists{};
    bool nested_lists{};
    void account(const Type& type,bool repeated=false) {
        if (type.is_product()) {
            for (const auto& member:columns(type)) account(*member.type,repeated);
        } else if (type.is_collection()) {
            if (type.is_array() && !type.extent) return;
            const auto& item=type.elements[0];
            if (type.is_list()) {
                ++lists;
                // Variable strides and repeated inner lists can consume
                // the entire aggregate budget in a single result.
                nested_lists|=repeated || item.is_collection() || item.is_product();
            }
            account(item,repeated || type.is_list() || type.extent>1);
        } else if (type.is_blob()) blobs+=repeated?2:1;
    }
    bool sum() const { return option || result; }
    unsigned offset() const { return sum()?4:unsigned(tag); }
    unsigned error_offset() const { return cases?8:4; }
    bool dynamic() const { return blobs || lists || nested_lists; }
    unsigned initial() const { return dynamic()?4096:capacity; }
    unsigned maximum() const {
        // Several fields can share storage in Syntrel but require separate
        // wire copies. Bound the automatic retry by the live payload budget.
        constexpr ExecutionLimits limits{};
        const auto list_bytes=nested_lists?limits.list_live_bytes:std::min(limits.list_live_bytes,lists*limits.list_elements*8);
        return capacity+list_bytes+(blobs>1?limits.blob_live_bytes:blobs*default_blob_bytes);
    }
};

unsigned width(const Type& type) {
    return type.kind==TypeKind::Unit?1:binding_type(type).bytes;
}

ReturnLayout layout(const Type& type) {
    ReturnLayout out;
    out.tag=tagged(type);
    out.option=type.is_sum() && type.nominal=="Option" && type.type_arguments.size()==1;
    out.result=type.is_result();
    out.value=out.sum()?&type.type_arguments[0]:out.tag?&type.elements[1]:&type;
    out.capacity=out.offset();
    if (out.value->is_product()) {
        if (!flatten(*out.value,"field",out.fields)) return {};
        for (const auto& member:out.fields) {
            out.capacity+=width(*member.type);
            out.account(*member.type);
        }
    } else {
        if (!binding_type(*out.value).bytes && !(out.sum() && out.value->kind==TypeKind::Unit)) return {};
        out.capacity+=width(*out.value);
        out.account(*out.value);
    }
    out.minimum=out.capacity;
    if (out.option) out.minimum=4; // None has no payload
    if (!out.result) return out;
    const auto& error=type.type_arguments[1];
    unsigned low=4,high=4;
    if (error.is_sum()) {
        // Only homogeneous, single-field alternatives can share one
        // typed error property. Nullary alternatives have no such field.
        // Each switch arm adds bytecode to one JVM constructor (64 KiB
        // method limit). Fall back to the packed API for large switches.
        if (error.elements.empty() || error.elements.size()>1024) return {};
        out.cases=&error;
        low=UINT_MAX;
        for (size_t i=0;i<error.elements.size();++i) {
            const auto& alt=error.elements[i].elements;
            if (alt.size()>1 || error.fields[i].find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")!=std::string::npos) return {};
            if (!alt.empty()) {
                if (!width(alt[0]) || (out.error && *out.error!=alt[0])) return {};
                out.error=&alt[0];
            }
            const unsigned size=8+(alt.empty()?0:width(alt[0]));
            low=std::min(low,size);
            high=std::max(high,size);
        }
    } else {
        if (!width(error)) return {};
        out.error=&error;
        low=high=4+width(error);
    }
    if (out.error) out.account(*out.error);
    out.minimum=std::min(out.minimum,low);
    out.capacity=std::max(out.capacity,high);
    return out;
}

bool variable(const NativeEntry& abi) {
    if (abi.result.is_sum() || abi.result.is_collection() || abi.result.is_blob() || abi.result.is_product()) return true;
    for (const auto& t:abi.parameters) if (t.is_blob() || t.is_collection() || t.is_product()) return true;
    return false;
}

// The JVM permits 255 slots, with long and double taking two each.
bool supported(const NativeEntry& abi) {
    unsigned slots=0,bytes=0;
    const auto args=parameters(abi);
    if (!abi.parameters.empty() && args.empty()) return false;
    for (const auto& member:args) {
        const auto& type=*member.type;
        auto arg=binding_type(type);
        if (!arg.bytes) return false;
        const bool wide=type.kind==TypeKind::Unsigned ? type.bits==32 : !type.is_blob() && !type.is_collection() && arg.bytes==8;
        slots+=wide?2:1;
        if (slots>255) return false;
        bytes+=arg.bytes;
    }
    auto out=layout(abi.result);
    constexpr ExecutionLimits limits{};
    return out.value && out.minimum==abi.result_bytes && bytes==abi.args_bytes &&
           bytes<=limits.list_live_bytes && out.capacity<=limits.list_live_bytes;
}

void java_read(std::ostringstream& decode,const Type* type,const std::string& field,
               const std::string& offset,bool advance) {
    auto leaf=binding_type(*type);
    decode<<"        if ("<<offset<<" > output.length - "<<leaf.bytes<<") throw new java.lang.IllegalStateException(\"truncated result\");\n";
    if (type->is_blob()) {
        decode<<"        long length = bytes.getLong("<<offset<<");\n"
              <<"        if (length < 0 || length > output.length - 8 - "<<offset
              <<") throw new java.lang.IllegalStateException(\"invalid result length\");\n"
              <<"        "<<field<<" = ";
        if (type->kind==TypeKind::Text)
            decode<<"new java.lang.String(output, "<<offset<<" + 8, (int)length, java.nio.charset.StandardCharsets.UTF_8)";
        else
            decode<<"java.util.Arrays.copyOfRange(output, "<<offset<<" + 8, "<<offset<<" + 8 + (int)length)";
    } else {
        const auto raw=type->kind==TypeKind::Bool?"byte":
            type->kind==TypeKind::Unsigned && type->bits==64?"long":leaf.java;
        decode<<"        "<<raw<<" raw = bytes.get"<<leaf.buffer<<"("<<offset<<");\n"
              <<"        "<<field<<" = raw";
        if (type->kind==TypeKind::Bool) decode<<" != 0";
        if (type->kind==TypeKind::Unsigned) {
            if (type->bits==64)
                decode<<" < 0 ? java.math.BigInteger.valueOf(raw & 0x7fffffffffffffffL).setBit(63) : java.math.BigInteger.valueOf(raw)";
            else decode<<" & "<<((uint64_t{1}<<type->bits)-1)<<(type->bits==32?"L":"");
        }
    }
    decode<<";\n";
    if (advance) decode<<"        "<<offset<<" += "<<leaf.bytes<<(type->is_blob()?" + (int)length":"")<<";\n";
}

std::string java_array(const std::string& type,const std::string& count) {
    auto dim=type.find('[');
    return "new "+type.substr(0,dim)+"[(int)"+count+"]"+type.substr(dim+2);
}

void java_rows(Items* items,std::ostringstream& decode,const Type& type,const std::string& field,
               unsigned depth,bool nested) {
    const auto& item=type.elements[0];
    const auto element=row_type(item,items);
    const auto count="count"+std::to_string(depth),index="j"+std::to_string(depth);
    if (type.is_list()) {
        decode<<"        if (pos > output.length - 8) throw new java.lang.IllegalStateException(\"truncated list count\");\n"
              <<"        long "<<count<<" = bytes.getLong(pos); pos += 8;\n"
              <<"        if ("<<count<<" < 0 || "<<count<<" > "<<default_list_elements
              <<") throw new java.lang.IllegalStateException(\"invalid list count\");\n";
    } else {
        decode<<"        int "<<count<<" = "<<type.extent<<";\n";
        if (!type.extent) decode<<"        if (bytes.get(pos++) != 0) throw new java.lang.IllegalStateException(\"invalid array marker\");\n";
    }
    decode<<"        if ("<<count<<" > (output.length - pos) / "<<element.bytes
          <<") throw new java.lang.IllegalStateException(\"truncated collection\");\n";
    const auto charge=item.is_product()?columns(item).size()+1:1;
    if (nested || item.is_product())
        decode<<"        if ((slots -= "<<count<<" * "<<charge<<") < 0) throw new java.nio.BufferOverflowException();\n";
    decode<<"        "<<field<<" = "<<java_array(binding_type(type,items).java,count)<<";\n"
          <<"        for (int "<<index<<"=0; "<<index<<"<"<<count<<"; ++"<<index<<") {\n";
    const auto child=field+"["+index+"]";
    if (item.is_collection()) java_rows(items,decode,item,child,depth+1,true);
    else if (item.is_product()) {
        std::ostringstream args;
        unsigned i=0;
        for (const auto& f:columns(item)) {
            const auto v="v"+std::to_string(depth)+"_"+std::to_string(i);
            args<<(i++?", ":"")<<v;
            decode<<"        "<<binding_type(*f.type,items).java<<" "<<v<<"; {\n";
            if (f.type->is_collection()) java_rows(items,decode,*f.type,v,depth+1,true);
            else java_read(decode,f.type,v,"pos",true);
            decode<<"        }\n";
        }
        decode<<"        "<<child<<" = new "<<element.java<<"("<<args.str()<<");\n";
    } else java_read(decode,&item,child,"pos",true);
    decode<<"        }\n";
}

void java_field(Items* items,std::ostringstream& fields,std::ostringstream& decode,const Type* type,
                const char* field,unsigned start,const char* active,bool advance=false) {
    if (!type || type->kind==TypeKind::Unit) return;
    auto leaf=binding_type(*type,items);
    const auto offset=advance?"cursor":std::to_string(start);
    fields<<"    public final "<<leaf.java<<" "<<field<<";\n";
    decode<<"      if ("<<active<<") {\n";
    if (type->is_collection()) {
        decode<<"        int pos = "<<offset<<";\n";
        java_rows(items,decode,*type,field,0,type->elements[0].is_collection());
        if (advance) decode<<"        cursor = pos;\n";
    } else java_read(decode,type,field,offset,advance);
    const bool reference=type->is_collection() || type->is_blob() || (type->kind==TypeKind::Unsigned && type->bits==64);
    decode<<"      } else "<<field<<" = "<<(reference?"null":type->kind==TypeKind::Bool?"false":"0")<<";\n";
}

void java_write(std::ostringstream& pack,const Type& type,const std::string& id) {
    const auto arg=binding_type(type);
    std::string value=id;
    if (type.kind==TypeKind::Bool) value="(byte)("+id+" ? 1 : 0)";
    if (type.kind==TypeKind::Unsigned) {
        if (type.bits==64) {
            pack<<"    if ("<<id<<" == null || "<<id<<".signum() < 0 || "<<id<<".bitLength() > 64)";
            value+=".longValue()";
        } else {
            pack<<"    if ("<<id<<" < 0 || "<<id<<" > "<<((uint64_t{1}<<type.bits)-1)<<"L)";
            value=std::string(type.bits==8?"(byte)":type.bits==16?"(short)":"(int)")+id;
        }
        pack<<" throw new java.lang.IllegalArgumentException(\""<<id<<" outside UInt["<<type.bits<<"]\");\n";
    }
    pack<<"    input.put"<<arg.buffer<<"("<<value<<");\n";
}

// The first pass snapshots the shape and encodes text once. Reuse those
// row references in the second pass so a changed parent cannot alter size.
std::string encoded_array(Items* items,const Type& type) {
    auto encoded=binding_type(type,items).java;
    if (innermost(type).kind==TypeKind::Text)
        encoded="byte[]"+encoded.substr(encoded.find('['));
    return encoded;
}

void java_pack_rows(Items* items,std::vector<std::string>& snapshots,std::ostringstream& prepare,std::ostringstream& pack,const Type& type,
                    const std::string& source,const std::string& saved,unsigned depth,
                    bool nested,unsigned fixed) {
    constexpr ExecutionLimits limits{};
    const auto& item=type.elements[0];
    const auto element=row_type(item,items);
    const auto count=source+".length",index="j"+std::to_string(depth);
    prepare<<"    if ("<<source<<" == null || "<<count<<(type.is_list()?" > ":" != ")
           <<(type.is_list()?limits.list_elements:type.extent)
           <<") throw new java.lang.IllegalArgumentException(\"invalid collection size\");\n";
    const auto charge=item.is_product()?columns(item).size()+1:1;
    if (nested || item.is_product())
        prepare<<"    if ((slots -= "<<count<<" * "<<charge<<") < 0) throw new java.lang.IllegalArgumentException(\"nested input exceeds budget\");\n";
    if (type.is_list()) {
        prepare<<"    if ("<<count<<" > ("<<limits.list_live_bytes<<" - extra) / "<<element.bytes
               <<") throw new java.lang.IllegalArgumentException(\"input exceeds list budget\");\n"
               <<"    extra += "<<count<<" * "<<element.bytes<<"; size += "<<count<<" * "<<element.bytes<<";\n";
        pack<<"    input.putLong("<<saved<<".length);\n";
    } else if (type.extent==0) pack<<"    input.put((byte)0);\n";
    if (item.is_product()) {
        const auto row="record"+std::to_string(depth);
        prepare<<"    "<<(depth?"":element.java+"[] ")<<saved<<" = "<<source<<".clone();\n"
               <<"    for ("<<element.java<<" "<<row<<" : "<<saved<<") {\n"
               <<"      if ("<<row<<" == null) throw new java.lang.IllegalArgumentException(\"null item\");\n";
        pack<<"    for ("<<element.java<<" "<<row<<" : "<<saved<<") {\n";
        for (const auto& f:columns(item)) {
            const auto id=row+"."+f.name;
            if (f.type->is_collection()) {
                // One typed queue per field path preserves row boundaries
                // even when a sibling field has a different nesting depth.
                const auto encoded=encoded_array(items,*f.type);
                const auto queue="q"+std::to_string(snapshots.size());
                const auto local="saved"+std::to_string(depth);
                snapshots.push_back(encoded);
                prepare<<"      { "<<encoded<<" "<<local<<";\n";
                pack<<"      { "<<encoded<<" "<<local<<" = "<<queue<<".removeFirst();\n";
                java_pack_rows(items,snapshots,prepare,pack,*f.type,id,local,depth+1,true,fixed);
                prepare<<"        "<<queue<<".addLast("<<local<<"); }\n";
                pack<<"      }\n";
                continue;
            }
            if (!f.type->is_blob()) { java_write(pack,*f.type,id); continue; }
            prepare<<"      { if ("<<id<<" == null) throw new java.lang.IllegalArgumentException(\"null field\");\n"
                   <<"        byte[] part = "<<(f.type->kind==TypeKind::Text?"utf8("+id+")":id)<<";\n"
                   <<"        if (part.length > "<<limits.blob_bytes<<" || size > "
                   <<(limits.blob_live_bytes+fixed)<<" + extra - part.length) throw new java.lang.IllegalArgumentException(\"input exceeds blob budget\");\n"
                   <<"        parts.add(part); size += part.length; }\n";
            pack<<"      { byte[] part = parts.get(nextPart++); input.putLong(part.length).put(part); }\n";
        }
        prepare<<"    }\n";
        pack<<"    }\n";
        return;
    }
    const auto encoded=encoded_array(items,type);
    prepare<<"    "<<(depth?"":encoded+" ")<<saved<<" = "
           <<(item.is_collection() || item.is_blob()?java_array(encoded,count):source)<<";\n";
    if (item.is_collection() || item.is_blob()) {
        const auto value="row"+std::to_string(depth);
        const auto child=saved+"["+index+"]";
        prepare<<"    for (int "<<index<<"=0; "<<index<<"<"<<count<<"; ++"<<index<<") {\n"
               <<"      "<<element.java<<" "<<value<<" = "<<source<<"["<<index<<"];\n";
        pack<<"    for (int "<<index<<"=0; "<<index<<"<"<<saved<<".length; ++"<<index<<") {\n";
        if (item.is_collection()) java_pack_rows(items,snapshots,prepare,pack,item,value,child,depth+1,true,fixed);
        else {
            prepare<<"      if ("<<value<<" == null) throw new java.lang.IllegalArgumentException(\"null element\");\n"
                   <<"      byte[] payload = "<<(item.kind==TypeKind::Text?"utf8("+value+")":value)<<";\n"
                   <<"      if (payload.length > "<<limits.blob_bytes<<" || size > "
                   <<(limits.blob_live_bytes+fixed)<<" + extra - payload.length) throw new java.lang.IllegalArgumentException(\"input exceeds blob budget\");\n"
                   <<"      "<<child<<" = payload; size += payload.length;\n";
            pack<<"        input.putLong("<<child<<".length).put("<<child<<");\n";
        }
        prepare<<"    }\n";
        pack<<"    }\n";
    } else {
        pack<<"    for ("<<element.java<<" item : "<<saved<<") {\n";
        java_write(pack,item,"item");
        pack<<"    }\n";
    }
}

std::string java_outcome(Items* items,const ReturnLayout& out,const char* name) {
    std::ostringstream fields,decode;
    fields<<"  public static final class "<<name<<" {\n    public final int status, site;\n";
    decode<<"    private "<<name<<"(int status, int site, byte[] output) {\n"
          <<"      this.status = status; this.site = site; int slots = "<<nested_slots<<";\n"
          <<"      java.nio.ByteBuffer bytes = java.nio.ByteBuffer.wrap(output).order(java.nio.ByteOrder.LITTLE_ENDIAN);\n";
    if (out.tag) {
        fields<<"    public final int tag;\n";
        decode<<"      tag = status == OK ? output[0] & 255 : 0;\n";
    }
    if (out.sum()) {
        fields<<"    public final boolean "<<(out.option?"isNone, isSome":"isOk, isErr")<<";\n";
        decode<<"      int arm = status == OK ? bytes.getInt(0) : -1;\n"
              <<"      if (status == OK && arm != 0 && arm != 1) throw new java.lang.IllegalStateException(\"invalid variant\");\n"
              <<"      "<<(out.option?"isNone":"isOk")<<" = arm == 0;\n"
              <<"      "<<(out.option?"isSome":"isErr")<<" = arm == 1;\n";
    }
    if (out.cases) {
        fields<<"    public final java.lang.String errorCase;\n    public final boolean hasErrorValue;\n";
        decode<<"      if (isErr) {\n        switch (bytes.getInt(4)) {\n";
        for (size_t i=0;i<out.cases->fields.size();++i)
            decode<<"        case "<<i<<": errorCase = \""<<out.cases->fields[i]<<"\"; hasErrorValue = "
                  <<(out.cases->elements[i].elements.empty()?"false":"true")<<"; break;\n";
        decode<<"        default: throw new java.lang.IllegalStateException(\"invalid error variant\");\n"
              <<"        }\n      } else { errorCase = null; hasErrorValue = false; }\n";
    }
    const auto active=out.option?"isSome":out.result?"isOk":"status == OK";
    if (out.fields.empty()) java_field(items,fields,decode,out.value,"value",out.offset(),active);
    else {
        decode<<"      int cursor = "<<out.offset()<<";\n";
        for (const auto& member:out.fields)
            java_field(items,fields,decode,member.type,member.name.c_str(),0,active,true);
    }
    java_field(items,fields,decode,out.error,"error",out.error_offset(),out.cases?"hasErrorValue":"isErr");
    return fields.str()+decode.str()+"    }\n  }\n";
}
}

std::string java_binding(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi)) return {};
    constexpr ExecutionLimits limits{};
    Items catalog{name,{}};
    auto* items=&catalog;
    const auto out=layout(abi.result);
    const auto outcome=name=="Outcome"?"CallOutcome":"Outcome";
    std::ostringstream code,prepare,pack;
    std::vector<std::string> snapshots;
    code<<"  public static "<<outcome<<" evaluate(";
    bool text=false;
    prepare<<"    int size = "<<abi.args_bytes<<", extra = 0, slots = "<<nested_slots<<";\n";
    unsigned i=0;
    for (const auto& member:parameters(abi)) {
        const auto& type=*member.type;
        const auto arg=binding_type(type,items);
        const auto& id=member.name;
        code<<(i++?", ":"")<<arg.java<<" "<<id;
        if (type.is_collection()) {
            text|=contains_text(type);
            java_pack_rows(items,snapshots,prepare,pack,type,id,"encoded"+std::to_string(i),0,
                           type.elements[0].is_collection(),abi.args_bytes);
            continue;
        }
        if (type.is_blob()) {
            prepare<<"    if ("<<id<<" == null) throw new java.lang.IllegalArgumentException(\"null "<<id<<"\");\n";
            auto bytes=id;
            if (type.kind==TypeKind::Text) {
                text=true;
                bytes="encoded"+std::to_string(i);
                prepare<<"    byte[] "<<bytes<<" = utf8("<<id<<");\n";
            }
            prepare<<"    if ("<<bytes<<".length > "<<limits.blob_bytes<<" || size > "
                   <<(limits.blob_live_bytes+abi.args_bytes)<<" + extra - "<<bytes<<".length) "
                   <<"throw new java.lang.IllegalArgumentException(\"input exceeds blob budget\");\n"
                   <<"    size += "<<bytes<<".length;\n";
            pack<<"    input.putLong("<<bytes<<".length).put("<<bytes<<");\n";
            continue;
        }
        java_write(pack,type,id);
    }
    code<<") {\n";
    if (!catalog.entries.empty())
        code<<"    java.util.ArrayList<byte[]> parts = new java.util.ArrayList<>(); int nextPart = 0;\n";
    for (size_t j=0;j<snapshots.size();++j)
        code<<"    java.util.ArrayDeque<"<<snapshots[j]<<"> q"<<j<<" = new java.util.ArrayDeque<>();\n";
    code<<prepare.str()
        <<"    java.nio.ByteBuffer input = java.nio.ByteBuffer.allocate(size).order(java.nio.ByteOrder.LITTLE_ENDIAN);\n"
        <<pack.str()
        <<"    byte[] output = new byte["<<out.initial()<<"];\n"
        <<"    int[] site = new int[1];\n";
    const auto call="limited(input.array(), output, "+std::to_string(limits.steps)+"L, "+
                    std::to_string(limits.call_depth)+"L, site)";
    code<<"    int status = "<<call<<";\n";
    if (out.dynamic())
        code<<"    if (status == OUTPUT_SIZE) {\n"
            <<"      output = new byte["<<out.maximum()<<"];\n"
            <<"      status = "<<call<<";\n    }\n";
    code<<"    try { return new "<<outcome<<"(status, site[0], output); }\n"
        <<"    catch (java.nio.BufferOverflowException tooLarge) { return new "<<outcome<<"(OUTPUT_SIZE, 0, output); }\n  }\n";
    if (text) code<<R"(  private static byte[] utf8(java.lang.String text) {
    if (text.length() > )"<<limits.blob_bytes<<R"() throw new java.lang.IllegalArgumentException("text exceeds blob budget");
    try {
      java.nio.ByteBuffer encoded = java.nio.charset.StandardCharsets.UTF_8.newEncoder()
          .encode(java.nio.CharBuffer.wrap(text));
      byte[] bytes = new byte[encoded.remaining()];
      encoded.get(bytes);
      return bytes;
    } catch (java.nio.charset.CharacterCodingException bad) {
      throw new java.lang.IllegalArgumentException("malformed UTF-16", bad);
    }
  }
)";
    auto result=java_outcome(items,out,outcome);
    std::ostringstream classes;
    for (const auto& entry:catalog.entries) {
        const auto fields=columns(*entry.type);
        classes<<"  public static final class "<<entry.binding.java<<" {\n";
        for (const auto& f:fields)
            classes<<"    public final "<<binding_type(*f.type,items).java<<" "<<f.name<<";\n";
        classes<<"    public "<<entry.binding.java<<"(";
        for (size_t j=0;j<fields.size();++j)
            classes<<(j?", ":"")<<binding_type(*fields[j].type,items).java<<" "<<fields[j].name;
        classes<<") {\n";
        for (const auto& f:fields)
            classes<<"      this."<<f.name<<" = "<<f.name<<";\n";
        classes<<"    }\n  }\n";
    }
    return classes.str()+result+code.str();
}

std::string ios_scalars(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi) || variable(abi)) return {};
    // All supported iOS slices are little-endian. Copy one scalar at a time
    // to avoid unaligned accesses and implicit C struct padding.
    std::ostringstream code,pack;
    code<<"typedef struct { int32_t status; uint32_t site; "<<binding_type(abi.result).c<<" value; } "<<name<<"_Outcome;\n"
        <<"static inline "<<name<<"_Outcome "<<name<<"_evaluate(";
    unsigned offset=0,i=0;
    for (const auto& type:abi.parameters) {
        auto arg=binding_type(type);
        code<<(i?", ":"")<<arg.c<<" a"<<i;
        pack<<"    __builtin_memcpy(input + "<<offset<<", &a"<<i<<", "<<arg.bytes<<");\n";
        offset+=arg.bytes;
        ++i;
    }
    if (!i) code<<"void";
    code<<") {\n    "<<name<<"_Outcome result = {0, 0, 0};\n"
        <<"    uint8_t input["<<(offset?offset:1)<<"];\n"<<pack.str()
        <<"    result.status = "<<name<<"_call(input, "<<offset<<", (uint8_t *)&result.value, "
        <<abi.result_bytes<<", &result.site);\n    return result;\n}\n";
    return code.str();
}

namespace {
void objc_read(std::ostringstream& body,const Type* type,const std::string& field,
               const std::string& offset,bool advance) {
    auto leaf=binding_type(*type);
    body<<"        if ("<<offset<<" > output.length || output.length - "<<offset<<" < "<<leaf.bytes
        <<") { result->_status = "<<SYNTREL_INTERNAL<<"; return result; }\n";
    if (type->is_blob()) {
        body<<"        uint64_t length; memcpy(&length, bytes + "<<offset<<", 8);\n"
            <<"        if (length > output.length - 8 - "<<offset<<") { result->_status = "<<SYNTREL_INTERNAL<<"; return result; }\n";
        if (type->kind==TypeKind::Text)
            // Prefix a non-BOM byte in the consumed length field and remove
            // that character after decoding, preserving all leading U+FEFF.
            body<<"        uint8_t *start = bytes + "<<offset<<" + 7;\n"
                <<"        *start = 'x';\n"
                <<"        NSString *text = [[NSString alloc] initWithBytes:start length:length+1 encoding:NSUTF8StringEncoding];\n"
                <<"        "<<field<<" = [text substringFromIndex:1];\n";
        else
            body<<"        "<<field<<" = [NSData dataWithBytes:bytes + "<<offset<<" + 8 length:length];\n";
        body<<"        if (!"<<field<<") { result->_status = "<<SYNTREL_INTERNAL<<"; return result; }\n";
    } else {
        body<<"        memcpy(&"<<field<<", bytes + "<<offset<<", "<<leaf.bytes<<");\n";
    }
    if (advance) body<<"        "<<offset<<" += "<<leaf.bytes<<(type->is_blob()?" + length":"")<<";\n";
}

void objc_rows(Items* items,std::ostringstream& body,const Type& type,const std::string& field,
               unsigned depth,bool nested) {
    const auto& item=type.elements[0];
    const auto element=row_type(item,items);
    const auto suffix=std::to_string(depth);
    const auto count="count"+suffix,values="values"+suffix,index="j"+suffix;
    body<<"        if (pos > output.length || output.length - pos < "<<binding_type(type).bytes
        <<") { result->_status = "<<SYNTREL_INTERNAL<<"; return result; }\n";
    if (type.is_list())
        body<<"        uint64_t "<<count<<"; memcpy(&"<<count<<", bytes+pos, 8); pos += 8;\n";
    else {
        body<<"        uint64_t "<<count<<" = "<<type.extent<<";\n";
        if (!type.extent)
            body<<"        if (bytes[pos++] != 0) { result->_status = "<<SYNTREL_INTERNAL<<"; return result; }\n";
    }
    body<<"        if ("<<count<<" > "<<default_list_elements<<" || "<<count<<" > (output.length-pos)/"<<element.bytes
        <<") { result->_status = "<<SYNTREL_INTERNAL<<"; return result; }\n";
    const auto charge=item.is_product()?columns(item).size()+1:1;
    if (nested || item.is_product())
        body<<"        if ("<<count<<" > slots / "<<charge<<") { result = [[self class] new]; result->_status = "<<SYNTREL_OUTPUT_SIZE<<"; return result; }\n"
            <<"        slots -= "<<count<<" * "<<charge<<";\n";
    body<<"        NSMutableArray *"<<values<<" = [NSMutableArray arrayWithCapacity:"<<count<<"];\n"
        <<"        for (NSUInteger "<<index<<"=0; "<<index<<"<"<<count<<"; ++"<<index<<") {\n"
        <<"            "<<element.c<<" item"<<suffix<<";\n";
    if (item.is_collection()) objc_rows(items,body,item,"item"+suffix,depth+1,true);
    else if (item.is_product()) {
        std::ostringstream args;
        unsigned i=0;
        for (const auto& f:columns(item)) {
            const auto v="v"+std::to_string(depth)+"_"+std::to_string(i);
            args<<(i?" arg"+std::to_string(i):"initWithValue")<<":"<<v;
            ++i;
            body<<"            "<<binding_type(*f.type,items).c<<" "<<v<<"; {\n";
            if (f.type->is_collection()) objc_rows(items,body,*f.type,v,depth+1,true);
            else objc_read(body,f.type,v,"pos",true);
            body<<"            }\n";
        }
        body<<"            item"<<suffix<<" = [[SYN"<<items->module<<element.java<<" alloc] "<<args.str()<<"];\n";
    } else objc_read(body,&item,"item"+suffix,"pos",true);
    body<<"            ["<<values<<" addObject:"<<(item.is_product() || item.is_blob() || item.is_collection()?"item"+suffix:"@(item"+suffix+")")
        <<"];\n        }\n        "<<field<<" = ["<<values<<" copy];\n";
}

void objc_field(Items* items,std::ostringstream& header,std::ostringstream& body,const Type* type,
                const char* field,unsigned start,const char* active,bool advance=false) {
    if (!type || type->kind==TypeKind::Unit) return;
    auto leaf=binding_type(*type,items);
    const auto offset=advance?"cursor":std::to_string(start);
    header<<"@property(nonatomic, readonly"<<((type->is_blob() || type->is_collection())?", copy, nullable":"")<<") "
          <<leaf.c<<" "<<field<<";\n";
    body<<"    if ("<<active<<") {\n";
    if (type->is_collection()) {
        body<<"        NSUInteger pos = "<<offset<<";\n";
        objc_rows(items,body,*type,"result->_"+std::string(field),0,type->elements[0].is_collection());
        if (advance) body<<"        cursor = pos;\n";
    } else objc_read(body,type,"result->_"+std::string(field),offset,advance);
    body<<"    }\n";
}

void objc_blob(std::ostringstream& body,const Type& item,unsigned fixed) {
    constexpr ExecutionLimits limits{};
    const bool text=item.kind==TypeKind::Text;
    body<<"        if (![object isKindOfClass:["<<(text?"NSString":"NSData")
        <<" class]] || [object length] > "<<limits.blob_bytes<<") return result;\n"
        <<"        NSData *data = "<<(text?"encodeText(object)":"[object copy]")<<";\n"
        <<"        uint64_t size = data.length;\n"
        <<"        if (!data || size > "<<limits.blob_bytes<<" || input.length + size > "
        <<(limits.blob_live_bytes+fixed)<<" + extra - 8) return result;\n"
        <<"        [input appendBytes:&size length:8]; [input appendData:data];\n";
}

void objc_pack_rows(Items* items,std::ostringstream& body,const Type& type,const std::string& id,
                    unsigned depth,bool nested,unsigned fixed) {
    constexpr ExecutionLimits limits{};
    const auto& item=type.elements[0];
    const auto element=row_type(item,items);
    body<<"    if (!["<<id<<" isKindOfClass:[NSArray class]] || "<<id<<".count"<<(type.is_list()?" > ":" != ")
        <<(type.is_list()?limits.list_elements:type.extent)<<") return result;\n";
    const auto charge=item.is_product()?columns(item).size()+1:1;
    if (nested || item.is_product())
        body<<"    if ("<<id<<".count > slots / "<<charge<<") return result;\n    slots -= "<<id<<".count * "<<charge<<";\n";
    if (type.is_list())
        body<<"    uint64_t n"<<id<<" = "<<id<<".count;\n"
            <<"    if (n"<<id<<" > ("<<limits.list_live_bytes<<" - extra) / "<<element.bytes<<") return result;\n"
            <<"    extra += n"<<id<<" * "<<element.bytes<<";\n"
            <<"    [input appendBytes:&n"<<id<<" length:8];\n";
    else if (!type.extent) body<<"    [input increaseLengthBy:1];\n";
    if (item.is_collection()) {
        const auto row="row"+std::to_string(depth);
        body<<"    for (NSArray *"<<row<<" in "<<id<<") { @autoreleasepool {\n";
        objc_pack_rows(items,body,item,row,depth+1,true,fixed);
        body<<"    }}\n";
        return;
    }
    body<<"    for (id object in "<<id<<") {\n";
    if (item.is_product()) {
        body<<"        if (![object isKindOfClass:[SYN"<<items->module<<element.java<<" class]]) return result;\n"
            <<"        "<<element.c<<" row = object;\n        @autoreleasepool {\n";
        for (const auto& f:columns(item)) {
            const auto leaf=binding_type(*f.type,items);
            if (f.type->is_collection()) {
                const auto child="child"+std::to_string(depth);
                body<<"        { NSArray *"<<child<<" = row."<<f.name<<";\n";
                objc_pack_rows(items,body,*f.type,child,depth+1,true,fixed);
                body<<"        }\n";
            } else if (f.type->is_blob()) {
                body<<"        { id object = row."<<f.name<<";\n";
                objc_blob(body,*f.type,fixed);
                body<<"        }\n";
            } else {
                body<<"        { "<<leaf.c<<" x = row."<<f.name<<"; [input appendBytes:&x length:"<<leaf.bytes<<"]; }\n";
            }
        }
        body<<"        }\n";
    } else if (item.is_blob()) {
        objc_blob(body,item,fixed);
    } else {
        body<<"        if (![object isKindOfClass:[NSNumber class]]) return result;\n"
            <<"        NSNumber *n = object;\n";
        if (item.kind==TypeKind::Float)
            body<<"        "<<element.c<<" x = n."<<(item.bits==32?"floatValue":"doubleValue")<<";\n"
                <<"        if (![n isEqualToNumber:@(x)]) return result;\n";
        else {
            body<<"        if (!strchr(\"cCsSiIlLqQB\", n.objCType[0])) return result;\n";
            const auto method=item.kind==TypeKind::Unsigned?"unsignedLongLongValue":"longLongValue";
            body<<"        "<<element.c<<" x = ("<<element.c<<")n."<<method<<";\n"
                <<"        if (![n isEqualToNumber:@(x)]) return result;\n";
        }
        body<<"        [input appendBytes:&x length:"<<element.bytes<<"];\n";
    }
    body<<"    }\n";
}

void objc_outcome(Items* items,std::ostringstream& header,std::ostringstream& body,const ReturnLayout& out) {
    body<<"    if (result->_status) return result;\n    slots = "<<nested_slots<<";\n    uint8_t *bytes = output.mutableBytes;\n";
    if (out.tag) {
        header<<"@property(nonatomic, readonly) uint8_t tag;\n";
        body<<"    result->_tag = bytes[0];\n";
    }
    if (out.sum()) {
        const auto first=out.option?"isNone":"isOk";
        const auto second=out.option?"isSome":"isErr";
        header<<"@property(nonatomic, readonly) bool "<<first<<";\n"
              <<"@property(nonatomic, readonly) bool "<<second<<";\n";
        body<<"    uint32_t arm; memcpy(&arm, bytes, 4);\n"
            <<"    if (arm > 1) { result->_status = "<<SYNTREL_INTERNAL<<"; return result; }\n";
        if (out.cases) {
            header<<"@property(nonatomic, readonly, copy, nullable) NSString *errorCase;\n"
                  <<"@property(nonatomic, readonly) bool hasErrorValue;\n";
            body<<"    if (arm == 1) {\n        uint32_t variant; memcpy(&variant, bytes + 4, 4);\n"
                <<"        switch (variant) {\n";
            for (size_t i=0;i<out.cases->fields.size();++i)
                body<<"        case "<<i<<": result->_errorCase = @\""<<out.cases->fields[i]<<"\"; result->_hasErrorValue = "
                    <<(!out.cases->elements[i].elements.empty())<<"; break;\n";
            body<<"        default: result->_status = "<<SYNTREL_INTERNAL<<"; return result;\n        }\n    }\n";
        }
        body<<"    result->_"<<first<<" = arm == 0;\n    result->_"<<second<<" = arm == 1;\n";
    }
    const auto active=out.option?"arm == 1":out.result?"arm == 0":"true";
    if (out.fields.empty()) objc_field(items,header,body,out.value,"value",out.offset(),active);
    else {
        body<<"    NSUInteger cursor = "<<out.offset()<<";\n";
        for (const auto& member:out.fields)
            objc_field(items,header,body,member.type,member.name.c_str(),0,active,true);
    }
    objc_field(items,header,body,out.error,"error",out.error_offset(),out.cases?"result->_hasErrorValue":"arm == 1");
}
}

ObjcBinding objc_binding(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi) || !variable(abi)) return {};
    constexpr ExecutionLimits limits{};
    const auto cls="SYN"+name+"Outcome";
    Items catalog{name,{}};
    auto* items=&catalog;
    const auto out=layout(abi.result);
    std::ostringstream signature,swift,header,body;
    signature<<"+ ("<<cls<<" * _Nonnull)evaluate";
    swift<<" NS_SWIFT_NAME(evaluate(";
    unsigned i=0;
    const auto args=parameters(abi);
    for (const auto& member:args) {
        const auto& t=*member.type;
        if (i) signature<<" arg"<<i;
        signature<<":("<<binding_type(t,items).c<<((t.is_blob() || t.is_collection())?" _Nonnull":"")<<")a"<<i++;
        swift<<"_:";
    }
    swift<<"))";
    header<<"NS_SWIFT_NAME("<<name<<"Outcome)\n@interface "<<cls<<" : NSObject\n"
          <<"@property(nonatomic, readonly) int32_t status;\n"
          <<"@property(nonatomic, readonly) uint32_t site;\n";

    // Foundation's convenience encoders may interpret an initial U+FEFF as
    // file metadata. Convert a range of characters instead, without loss.
    for (const auto& member:args) if (contains_text(*member.type)) {
        body<<R"(static NSData *encodeText(NSString *text) {
    if (!text.length) return [NSData data];
    NSMutableData *data = [NSMutableData dataWithLength:MIN(text.length * 3, )"<<limits.blob_bytes<<R"()];
    NSUInteger used = 0;
    NSRange remaining;
    if (![text getBytes:data.mutableBytes maxLength:data.length usedLength:&used
               encoding:NSUTF8StringEncoding options:0 range:NSMakeRange(0, text.length)
         remainingRange:&remaining] || remaining.length) return nil;
    data.length = used;
    return data;
}
)";
        break;
    }
    body<<"@implementation "<<cls<<"\n"<<signature.str()<<" {\n"
        <<"    "<<cls<<" *result = ["<<cls<<" new];\n"
        <<"    result->_status = "<<SYNTREL_BAD_ARGUMENT<<";\n"
        <<"    NSMutableData *input = [NSMutableData data];\n    NSUInteger extra = 0, slots = "<<nested_slots<<"; (void)extra; (void)slots;\n";
    i=0;
    for (const auto& member:args) {
        const auto& t=*member.type;
        const auto id="a"+std::to_string(i++);
        if (t.is_collection()) {
            objc_pack_rows(items,body,t,id,0,t.elements[0].is_collection(),abi.args_bytes);
            continue;
        }
        if (!t.is_blob()) {
            body<<"    [input appendBytes:&"<<id<<" length:"<<binding_type(t).bytes<<"];\n";
            continue;
        }
        body<<"    if (!"<<id<<" || "<<id<<".length > "<<limits.blob_bytes<<") return result;\n"
            <<"    NSData *b"<<id<<" = "<<(t.kind==TypeKind::Text?"encodeText("+id+")":"["+id+" copy]")<<";\n"
            <<"    uint64_t n"<<id<<" = b"<<id<<".length;\n"
            <<"    if (!b"<<id<<" || n"<<id<<" > "<<limits.blob_bytes<<" || input.length + n"<<id<<" > "
            <<(limits.blob_live_bytes+abi.args_bytes-8)<<" + extra) return result;\n"
            <<"    [input appendBytes:&n"<<id<<" length:8];\n"
            <<"    [input appendData:b"<<id<<"];\n";
    }
    const auto call=name+"_call(input.bytes, input.length, output.mutableBytes, output.length, &result->_site)";
    body<<"    NSMutableData *output = [NSMutableData dataWithLength:"<<out.initial()<<"];\n"
        <<"    result->_status = "<<call<<";\n";
    if (out.dynamic())
        body<<"    if (result->_status == "<<SYNTREL_OUTPUT_SIZE<<") {\n"
            <<"        output.length = "<<out.maximum()<<";\n"
            <<"        result->_status = "<<call<<";\n    }\n";
    objc_outcome(items,header,body,out);
    header<<signature.str()<<swift.str()<<";\n@end\n#endif\n";
    body<<"    return result;\n}\n@end\n";
    ObjcBinding binding;
    binding.name=cls;
    std::ostringstream declarations,methods;
    declarations<<"#ifdef __OBJC__\n#import <Foundation/Foundation.h>\n";
    methods<<"#import \"binding.h\"\n";
    for (const auto& entry:catalog.entries)
        declarations<<"@class SYN"<<name<<entry.binding.java<<";\n";
    for (const auto& entry:catalog.entries) {
        const auto host=name+entry.binding.java;
        binding.items.push_back("SYN"+host);
        declarations<<"NS_SWIFT_NAME("<<host<<")\n@interface SYN"<<host<<" : NSObject\n"
                    <<"- (instancetype _Nonnull)init NS_UNAVAILABLE;\n+ (instancetype _Nonnull)new NS_UNAVAILABLE;\n";
        std::ostringstream ctor,labels,assign;
        ctor<<"- (instancetype _Nonnull)initWithValue";
        unsigned j=0;
        for (const auto& f:columns(*entry.type)) {
            const auto leaf=binding_type(*f.type,items);
            const bool blob=f.type->is_blob() || f.type->is_collection();
            declarations<<"@property(nonatomic, readonly"<<(blob?", copy, nonnull":"")<<") "<<leaf.c<<" "<<f.name<<";\n";
            if (j) ctor<<" arg"<<j;
            ctor<<":("<<leaf.c<<(blob?" _Nonnull":"")<<")v"<<j;
            labels<<"_:";
            assign<<"        _"<<f.name<<" = "<<(blob?"[":"")<<"v"<<j<<(blob?" copy]":"")<<";\n";
            ++j;
        }
        declarations<<ctor.str()<<" NS_SWIFT_NAME(init("<<labels.str()<<"));\n@end\n";
        methods<<"@implementation SYN"<<host<<"\n"<<ctor.str()<<" {\n    if ((self = [super init])) {\n"
               <<assign.str()<<"    }\n    return self;\n}\n@end\n";
    }
    binding.header=declarations.str()+header.str();
    binding.body=methods.str()+body.str();
    return binding;
}
}
