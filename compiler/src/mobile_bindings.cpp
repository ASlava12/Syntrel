#include "mobile.hpp"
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

bool variable(const NativeEntry& abi) {
    if (abi.result.is_blob() || tagged(abi.result)) return true;
    for (const auto& t:abi.parameters) if (t.is_blob()) return true;
    return false;
}

// The JVM permits 255 slots, with long and double taking two each.
bool supported(const NativeEntry& abi) {
    unsigned slots=0,bytes=0;
    for (const auto& type:abi.parameters) {
        auto arg=scalar(type);
        if (!arg.bytes) return false;
        const bool wide=type.kind==TypeKind::Unsigned ? type.bits==32 : !type.is_blob() && arg.bytes==8;
        slots+=wide?2:1;
        if (slots>255) return false;
        bytes+=arg.bytes;
    }
    if (tagged(abi.result)) return abi.result_bytes==9 && bytes==abi.args_bytes;
    auto result=scalar(abi.result);
    return result.bytes && result.bytes==abi.result_bytes && bytes==abi.args_bytes;
}
}

std::string java_binding(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi)) return {};
    constexpr ExecutionLimits limits{};
    const bool tag=tagged(abi.result);
    const auto& payload=tag?abi.result.elements[1]:abi.result;
    const auto result=scalar(payload);
    const char* raw=result.java;
    if (abi.result.kind==TypeKind::Bool) raw="byte";
    if (abi.result.kind==TypeKind::Unsigned && abi.result.bits==64) raw="long";
    const auto outcome=name=="Outcome"?"CallOutcome":"Outcome";
    std::ostringstream code,prepare,pack;
    code<<"  public static final class "<<outcome<<" {\n"
        <<"    public final int status, site;\n"
        <<(tag?"    public final int tag;\n":"")
        <<"    public final "<<result.java<<" value;\n"
        <<"    private "<<outcome<<"(int status, int site, "<<result.java<<" value"<<(tag?", int tag":"")<<") {\n"
        <<(tag?"      this.tag = tag;\n":"")
        <<"      this.status = status; this.site = site; this.value = value;\n    }\n  }\n"
        <<"  public static "<<outcome<<" evaluate(";
    bool text=false;
    prepare<<"    int size = "<<abi.args_bytes<<";\n";
    unsigned i=0;
    for (const auto& type:abi.parameters) {
        const auto arg=scalar(type);
        const auto id="a"+std::to_string(i);
        code<<(i++?", ":"")<<arg.java<<" "<<id;
        if (type.is_blob()) {
            prepare<<"    if ("<<id<<" == null) throw new java.lang.IllegalArgumentException(\"null "<<id<<"\");\n";
            auto bytes=id;
            if (type.kind==TypeKind::Text) {
                text=true;
                bytes=id+"Bytes";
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
        <<"    byte[] output = new byte["<<(payload.is_blob()?4096:result.bytes)<<"];\n"
        <<"    int[] site = new int[1];\n";
    const auto call="limited(input.array(), output, "+std::to_string(limits.steps)+"L, "+
                    std::to_string(limits.call_depth)+"L, site)";
    code<<"    int status = "<<call<<";\n";
    if (payload.is_blob()) {
        code<<"    if (status == OUTPUT_SIZE) {\n"
            <<"      output = new byte["<<(limits.blob_bytes+abi.result_bytes)<<"];\n"
            <<"      status = "<<call<<";\n    }\n"
            <<"    if (status != OK) return new "<<outcome<<"(status, site[0], null"<<(tag?", 0":"")<<");\n"
            <<"    long length = java.nio.ByteBuffer.wrap(output).order(java.nio.ByteOrder.LITTLE_ENDIAN).getLong("<<tag<<");\n"
            <<"    if (length < 0 || length > output.length - "<<abi.result_bytes<<") throw new java.lang.IllegalStateException(\"invalid result length\");\n"
            <<"    return new "<<outcome<<"(status, site[0], ";
        if (payload.kind==TypeKind::Text)
            code<<"new java.lang.String(output, "<<abi.result_bytes<<", (int)length, java.nio.charset.StandardCharsets.UTF_8)";
        else
            code<<"java.util.Arrays.copyOfRange(output, "<<abi.result_bytes<<", "<<abi.result_bytes<<" + (int)length)";
        if (tag) code<<", output[0] & 255";
    } else {
        code<<"    "<<raw<<" raw = java.nio.ByteBuffer.wrap(output).order(java.nio.ByteOrder.LITTLE_ENDIAN).get"<<result.buffer<<"();\n"
            <<"    return new "<<outcome<<"(status, site[0], raw";
        if (abi.result.kind==TypeKind::Bool) code<<" != 0";
        if (abi.result.kind==TypeKind::Unsigned) {
            if (abi.result.bits==64)
                code<<" < 0 ? java.math.BigInteger.valueOf(raw & 0x7fffffffffffffffL).setBit(63) : java.math.BigInteger.valueOf(raw)";
            else code<<" & "<<((uint64_t{1}<<abi.result.bits)-1)<<(abi.result.bits==32?"L":"");
        }
    }
    code<<");\n  }\n";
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

ObjcBinding objc_binding(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi) || !variable(abi)) return {};
    constexpr ExecutionLimits limits{};
    const auto cls="SYN"+name+"Outcome";
    const bool tag=tagged(abi.result);
    const auto& payload=tag?abi.result.elements[1]:abi.result;
    std::ostringstream signature,swift,header,body;
    signature<<"+ ("<<cls<<" * _Nonnull)evaluate";
    swift<<" NS_SWIFT_NAME(evaluate(";
    unsigned i=0;
    for (const auto& t:abi.parameters) {
        if (i) signature<<" arg"<<i;
        signature<<":("<<scalar(t).c<<(t.is_blob()?" _Nonnull":"")<<")a"<<i++;
        swift<<"_:";
    }
    swift<<"))";
    header<<"#ifdef __OBJC__\n#import <Foundation/Foundation.h>\n"
          <<"NS_SWIFT_NAME("<<name<<"Outcome)\n@interface "<<cls<<" : NSObject\n"
          <<"@property(nonatomic, readonly) int32_t status;\n"
          <<"@property(nonatomic, readonly) uint32_t site;\n"
          <<(tag?"@property(nonatomic, readonly) uint8_t tag;\n":"")
          <<"@property(nonatomic, readonly"<<(payload.is_blob()?", copy, nullable":"")<<") "
          <<scalar(payload).c<<" value;\n"<<signature.str()<<swift.str()<<";\n@end\n#endif\n";
    body<<"#import \"binding.h\"\n";
    // Foundation's convenience encoders may interpret an initial U+FEFF as
    // file metadata. Convert a range of characters instead, without loss.
    for (const auto& t:abi.parameters) if (t.kind==TypeKind::Text) {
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
    for (const auto& t:abi.parameters) {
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
    body<<"    NSMutableData *output = [NSMutableData dataWithLength:"<<(payload.is_blob()?4096:abi.result_bytes)<<"];\n"
        <<"    result->_status = "<<call<<";\n";
    if (payload.is_blob()) {
        body<<"    if (result->_status == "<<SYNTREL_OUTPUT_SIZE<<") {\n"
            <<"        output.length = "<<(limits.blob_bytes+abi.result_bytes)<<";\n"
            <<"        result->_status = "<<call<<";\n    }\n"
            <<"    if (result->_status) return result;\n"
            <<"    const uint8_t *bytes = output.bytes;\n"
            <<"    uint64_t length; memcpy(&length, bytes + "<<tag<<", 8);\n"
            <<"    if (length > output.length - "<<abi.result_bytes<<") { result->_status = "<<SYNTREL_INTERNAL<<"; return result; }\n";
        if (tag) body<<"    result->_tag = bytes[0];\n";
        if (payload.kind==TypeKind::Text)
            // Prefix a non-BOM byte in the consumed length field and remove
            // that character after decoding, preserving all leading U+FEFF.
            body<<"    uint8_t *start = (uint8_t *)output.mutableBytes + "<<(abi.result_bytes-1)<<";\n"
                <<"    *start = 'x';\n"
                <<"    NSString *text = [[NSString alloc] initWithBytes:start length:length+1 encoding:NSUTF8StringEncoding];\n"
                <<"    result->_value = [text substringFromIndex:1];\n";
        else
            body<<"    result->_value = [NSData dataWithBytes:bytes + "<<abi.result_bytes<<" length:length];\n";
        body<<"    if (!result->_value) result->_status = "<<SYNTREL_INTERNAL<<";\n";
    } else {
        body<<"    if (!result->_status) memcpy(&result->_value, output.bytes, "<<abi.result_bytes<<");\n";
    }
    body<<"    return result;\n}\n@end\n";
    return {cls,header.str(),body.str()};
}
}
