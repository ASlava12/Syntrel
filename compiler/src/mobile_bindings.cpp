#include "mobile.hpp"
#include <algorithm>
#include <climits>
#include <sstream>

namespace lang::detail {
namespace {
struct Scalar {
    const char* c;
    const char* java;
    const char* buffer; // ByteBuffer accessor suffix
    unsigned bytes;
};

Scalar scalar(const Type& type) {
    switch (type.kind) {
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
bool flatten(const Type& type,const std::string& path,std::vector<Member>& fields) {
    if (type.is_product()) {
        if (type.elements.empty()) return false;
        for (size_t i=0;i<type.elements.size();++i) {
            const auto part=type.is_tuple()?std::to_string(i):type.fields[i];
            if (part.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")
                !=std::string::npos) return false;
            if (!flatten(type.elements[i],path+"_"+part,fields)) return false;
        }
        return true;
    }
    if (!scalar(type).bytes || fields.size()>=255) return false;
    std::string name=path;
    // A nested a.b and a literal a_b can otherwise shadow one another.
    while (std::ranges::any_of(fields,[&](const Member& member){ return member.name==name; }))
        name+="_";
    fields.push_back({&type,std::move(name)});
    return true;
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
    unsigned minimum{},capacity{},blobs{};
    bool sum() const { return option || result; }
    unsigned offset() const { return sum()?4:unsigned(tag); }
    unsigned error_offset() const { return cases?8:4; }
    bool dynamic() const { return blobs || (error && error->is_blob()); }
    unsigned initial() const { return dynamic()?4096:capacity; }
    unsigned maximum() const {
        // Several fields can share storage in Syntrel but require separate
        // wire copies. Bound the automatic retry by the live payload budget.
        return capacity+(blobs>1?ExecutionLimits{}.blob_live_bytes:default_blob_bytes);
    }
};

unsigned width(const Type& type) {
    return type.kind==TypeKind::Unit?1:scalar(type).bytes;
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
            out.blobs+=member.type->is_blob();
        }
    } else {
        if (!scalar(*out.value).bytes && !(out.sum() && out.value->kind==TypeKind::Unit)) return {};
        out.capacity+=width(*out.value);
        out.blobs=out.value->is_blob();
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
    out.minimum=std::min(out.minimum,low);
    out.capacity=std::max(out.capacity,high);
    return out;
}

bool variable(const NativeEntry& abi) {
    if (abi.result.is_sum() || abi.result.is_blob() || abi.result.is_product()) return true;
    for (const auto& t:abi.parameters) if (t.is_blob() || t.is_product()) return true;
    return false;
}

// The JVM permits 255 slots, with long and double taking two each.
bool supported(const NativeEntry& abi) {
    unsigned slots=0,bytes=0;
    const auto args=parameters(abi);
    if (!abi.parameters.empty() && args.empty()) return false;
    for (const auto& member:args) {
        const auto& type=*member.type;
        auto arg=scalar(type);
        if (!arg.bytes) return false;
        const bool wide=type.kind==TypeKind::Unsigned ? type.bits==32 : !type.is_blob() && arg.bytes==8;
        slots+=wide?2:1;
        if (slots>255) return false;
        bytes+=arg.bytes;
    }
    auto out=layout(abi.result);
    return out.value && out.minimum==abi.result_bytes && bytes==abi.args_bytes;
}

void java_field(std::ostringstream& fields,std::ostringstream& decode,const Type* type,
                const char* field,unsigned start,const char* active,bool advance=false) {
    if (!type || type->kind==TypeKind::Unit) return;
    auto leaf=scalar(*type);
    const auto offset=advance?"cursor":std::to_string(start);
    fields<<"    public final "<<leaf.java<<" "<<field<<";\n";
    decode<<"      if ("<<active<<") {\n";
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
    const bool reference=type->is_blob() || (type->kind==TypeKind::Unsigned && type->bits==64);
    decode<<";\n";
    if (advance) decode<<"        cursor += "<<leaf.bytes<<(type->is_blob()?" + (int)length":"")<<";\n";
    decode<<"      } else "<<field<<" = "<<(reference?"null":type->kind==TypeKind::Bool?"false":"0")<<";\n";
}

std::string java_outcome(const ReturnLayout& out,const char* name) {
    std::ostringstream fields,decode;
    fields<<"  public static final class "<<name<<" {\n    public final int status, site;\n";
    decode<<"    private "<<name<<"(int status, int site, byte[] output) {\n"
          <<"      this.status = status; this.site = site;\n"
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
    if (out.fields.empty()) java_field(fields,decode,out.value,"value",out.offset(),active);
    else {
        decode<<"      int cursor = "<<out.offset()<<";\n";
        for (const auto& member:out.fields)
            java_field(fields,decode,member.type,member.name.c_str(),0,active,true);
    }
    java_field(fields,decode,out.error,"error",out.error_offset(),out.cases?"hasErrorValue":"isErr");
    return fields.str()+decode.str()+"    }\n  }\n";
}
}

std::string java_binding(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi)) return {};
    constexpr ExecutionLimits limits{};
    const auto out=layout(abi.result);
    const auto outcome=name=="Outcome"?"CallOutcome":"Outcome";
    std::ostringstream code,prepare,pack;
    code<<java_outcome(out,outcome)<<"  public static "<<outcome<<" evaluate(";
    bool text=false;
    prepare<<"    int size = "<<abi.args_bytes<<";\n";
    unsigned i=0;
    for (const auto& member:parameters(abi)) {
        const auto& type=*member.type;
        const auto arg=scalar(type);
        const auto& id=member.name;
        code<<(i++?", ":"")<<arg.java<<" "<<id;
        if (type.is_blob()) {
            prepare<<"    if ("<<id<<" == null) throw new java.lang.IllegalArgumentException(\"null "<<id<<"\");\n";
            auto bytes=id;
            if (type.kind==TypeKind::Text) {
                text=true;
                bytes="encoded"+std::to_string(i);
                prepare<<"    byte[] "<<bytes<<" = utf8("<<id<<");\n";
            }
            prepare<<"    if ("<<bytes<<".length > "<<limits.blob_bytes<<" || size > "
                   <<(limits.blob_live_bytes+abi.args_bytes)<<" - "<<bytes<<".length) "
                   <<"throw new java.lang.IllegalArgumentException(\"input exceeds blob budget\");\n"
                   <<"    size += "<<bytes<<".length;\n";
            pack<<"    input.putLong("<<bytes<<".length).put("<<bytes<<");\n";
            continue;
        }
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
    code<<") {\n"<<prepare.str()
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
    code<<"    return new "<<outcome<<"(status, site[0], output);\n  }\n";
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
    return code.str();
}

std::string ios_scalars(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi) || variable(abi)) return {};
    // All supported iOS slices are little-endian. Copy one scalar at a time
    // to avoid unaligned accesses and implicit C struct padding.
    std::ostringstream code,pack;
    code<<"typedef struct { int32_t status; uint32_t site; "<<scalar(abi.result).c<<" value; } "<<name<<"_Outcome;\n"
        <<"static inline "<<name<<"_Outcome "<<name<<"_evaluate(";
    unsigned offset=0,i=0;
    for (const auto& type:abi.parameters) {
        auto arg=scalar(type);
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
void objc_field(std::ostringstream& header,std::ostringstream& body,const Type* type,
                const char* field,unsigned start,const char* active,bool advance=false) {
    if (!type || type->kind==TypeKind::Unit) return;
    auto leaf=scalar(*type);
    const auto offset=advance?"cursor":std::to_string(start);
    header<<"@property(nonatomic, readonly"<<(type->is_blob()?", copy, nullable":"")<<") "
          <<leaf.c<<" "<<field<<";\n";
    body<<"    if ("<<active<<") {\n";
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
                <<"        result->_"<<field<<" = [text substringFromIndex:1];\n";
        else
            body<<"        result->_"<<field<<" = [NSData dataWithBytes:bytes + "<<offset<<" + 8 length:length];\n";
        body<<"        if (!result->_"<<field<<") result->_status = "<<SYNTREL_INTERNAL<<";\n";
    } else {
        body<<"        memcpy(&result->_"<<field<<", bytes + "<<offset<<", "<<leaf.bytes<<");\n";
    }
    if (advance) body<<"        cursor += "<<leaf.bytes<<(type->is_blob()?" + length":"")<<";\n";
    body<<"    }\n";
}

void objc_outcome(std::ostringstream& header,std::ostringstream& body,const ReturnLayout& out) {
    body<<"    if (result->_status) return result;\n    uint8_t *bytes = output.mutableBytes;\n";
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
    if (out.fields.empty()) objc_field(header,body,out.value,"value",out.offset(),active);
    else {
        body<<"    NSUInteger cursor = "<<out.offset()<<";\n";
        for (const auto& member:out.fields)
            objc_field(header,body,member.type,member.name.c_str(),0,active,true);
    }
    objc_field(header,body,out.error,"error",out.error_offset(),out.cases?"result->_hasErrorValue":"arm == 1");
}
}

ObjcBinding objc_binding(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi) || !variable(abi)) return {};
    constexpr ExecutionLimits limits{};
    const auto cls="SYN"+name+"Outcome";
    const auto out=layout(abi.result);
    std::ostringstream signature,swift,header,body;
    signature<<"+ ("<<cls<<" * _Nonnull)evaluate";
    swift<<" NS_SWIFT_NAME(evaluate(";
    unsigned i=0;
    const auto args=parameters(abi);
    for (const auto& member:args) {
        const auto& t=*member.type;
        if (i) signature<<" arg"<<i;
        signature<<":("<<scalar(t).c<<(t.is_blob()?" _Nonnull":"")<<")a"<<i++;
        swift<<"_:";
    }
    swift<<"))";
    header<<"#ifdef __OBJC__\n#import <Foundation/Foundation.h>\n"
          <<"NS_SWIFT_NAME("<<name<<"Outcome)\n@interface "<<cls<<" : NSObject\n"
          <<"@property(nonatomic, readonly) int32_t status;\n"
          <<"@property(nonatomic, readonly) uint32_t site;\n";
    body<<"#import \"binding.h\"\n";
    // Foundation's convenience encoders may interpret an initial U+FEFF as
    // file metadata. Convert a range of characters instead, without loss.
    for (const auto& member:args) if (member.type->kind==TypeKind::Text) {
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
        <<"    NSMutableData *input = [NSMutableData data];\n";
    i=0;
    for (const auto& member:args) {
        const auto& t=*member.type;
        const auto id="a"+std::to_string(i++);
        if (!t.is_blob()) {
            body<<"    [input appendBytes:&"<<id<<" length:"<<scalar(t).bytes<<"];\n";
            continue;
        }
        body<<"    if (!"<<id<<" || "<<id<<".length > "<<limits.blob_bytes<<") return result;\n"
            <<"    NSData *b"<<id<<" = "<<(t.kind==TypeKind::Text?"encodeText("+id+")":"["+id+" copy]")<<";\n"
            <<"    uint64_t n"<<id<<" = b"<<id<<".length;\n"
            <<"    if (!b"<<id<<" || n"<<id<<" > "<<limits.blob_bytes<<" || input.length + n"<<id<<" > "
            <<(limits.blob_live_bytes+abi.args_bytes-8)<<") return result;\n"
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
    objc_outcome(header,body,out);
    header<<signature.str()<<swift.str()<<";\n@end\n#endif\n";
    body<<"    return result;\n}\n@end\n";
    return {cls,header.str(),body.str()};
}
}
