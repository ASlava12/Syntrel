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

// The JVM permits 255 slots, with long and double taking two each.
bool supported(const NativeEntry& abi) {
    unsigned slots=0,bytes=0;
    for (const auto& type:abi.parameters) {
        auto arg=scalar(type);
        if (!arg.bytes) return false;
        const bool wide=type.kind==TypeKind::Unsigned ? type.bits==32 : arg.bytes==8;
        slots+=wide?2:1;
        if (slots>255) return false;
        bytes+=arg.bytes;
    }
    auto result=scalar(abi.result);
    return result.bytes && result.bytes==abi.result_bytes && bytes==abi.args_bytes;
}
}

std::string java_scalars(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi)) return {};
    constexpr ExecutionLimits limits{};
    const auto result=scalar(abi.result);
    const char* raw=result.java;
    if (abi.result.kind==TypeKind::Bool) raw="byte";
    if (abi.result.kind==TypeKind::Unsigned && abi.result.bits==64) raw="long";
    const auto outcome=name=="Outcome"?"CallOutcome":"Outcome";
    std::ostringstream code,pack;
    code<<"  public static final class "<<outcome<<" {\n"
        <<"    public final int status, site;\n"
        <<"    public final "<<result.java<<" value;\n"
        <<"    private "<<outcome<<"(int status, int site, "<<result.java<<" value) {\n"
        <<"      this.status = status; this.site = site; this.value = value;\n    }\n  }\n"
        <<"  public static "<<outcome<<" evaluate(";
    unsigned i=0;
    for (const auto& type:abi.parameters) {
        const auto arg=scalar(type);
        const auto id="a"+std::to_string(i);
        code<<(i++?", ":"")<<arg.java<<" "<<id;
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
    code<<") {\n"
        <<"    java.nio.ByteBuffer input = java.nio.ByteBuffer.allocate("<<abi.args_bytes<<").order(java.nio.ByteOrder.LITTLE_ENDIAN);\n"
        <<pack.str()
        <<"    byte[] output = new byte["<<result.bytes<<"];\n"
        <<"    int[] site = new int[1];\n"
        <<"    int status = limited(input.array(), output, "<<limits.steps<<"L, "<<limits.call_depth<<"L, site);\n"
        <<"    "<<raw<<" raw = java.nio.ByteBuffer.wrap(output).order(java.nio.ByteOrder.LITTLE_ENDIAN).get"<<result.buffer<<"();\n"
        <<"    return new "<<outcome<<"(status, site[0], raw";
    if (abi.result.kind==TypeKind::Bool) code<<" != 0";
    if (abi.result.kind==TypeKind::Unsigned) {
        if (abi.result.bits==64)
            code<<" < 0 ? java.math.BigInteger.valueOf(raw & 0x7fffffffffffffffL).setBit(63) : java.math.BigInteger.valueOf(raw)";
        else code<<" & "<<((uint64_t{1}<<abi.result.bits)-1)<<(abi.result.bits==32?"L":"");
    }
    code<<");\n  }\n";
    return code.str();
}

std::string ios_scalars(const NativeEntry& abi,const std::string& name) {
    if (!supported(abi)) return {};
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
}
