#include "../src/native_call.hpp"
#include "lang/numeric.hpp"

#include <algorithm>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <utility>

using namespace lang;
namespace {
std::size_t checks{};
void check(bool ok,std::string_view message) {
    ++checks;
    if (!ok) throw std::runtime_error(std::string(message));
}
void reject(std::string_view code,const std::function<void()>& fn,std::string_view message={}) {
    ++checks;
    try { fn(); }
    catch (const Diagnostic& d) {
        if (d.code==code && (message.empty() || d.what()==message)) return;
        throw std::runtime_error("unexpected "+d.code+": "+d.what());
    }
    throw std::runtime_error("missing diagnostic "+std::string(code));
}
// A test entry copies the supplied Bytes payload to the result buffer and
// reports success. This exercises the host checks independently of codegen.
template<bool exact>
int32_t return_wire(const uint8_t* input,uint64_t size,uint8_t* output,uint64_t capacity,
                    uint64_t,uint64_t,uint32_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,
                    uint64_t,uint64_t*,uint64_t*,uint64_t*,uint64_t*,uint32_t* site) {
    *site=0;
    if (size<8 || size-8>capacity) return SYNTREL_OUTPUT_SIZE;
    if constexpr (exact) output=detail::syntrel_jit_result(output,size-8);
    if (!output) return SYNTREL_OUTPUT_SIZE;
    std::copy(input+8,input+size,output);
    return SYNTREL_OK;
}
// Exercise the one-shot allocation callback without relying on codegen
// to produce a malformed request. Keep tracking state outside the call.
thread_local uint32_t* remote_trace{};
thread_local unsigned calls{};
uint32_t* bind_trace(uint32_t* trace) noexcept {
    return std::exchange(remote_trace,trace);
}
enum class Request:uint8_t { Valid, Missing, Zero, Repeat, Retry, TooLarge, Failed, BadData };
int32_t request_buffer(const uint8_t* input,uint64_t,uint8_t* context,uint64_t capacity,
                       uint64_t,uint64_t,uint32_t,uint64_t,uint64_t,uint64_t,uint64_t*,uint64_t*,uint32_t* site) {
    ++calls;
    *site=0;
    if (!remote_trace || remote_trace!=detail::CallTrace::current) return SYNTREL_BAD_ARGUMENT;
    auto request=static_cast<Request>(*input);
    if (request==Request::Missing) return SYNTREL_OK;
    if (request==Request::Zero)
        return detail::syntrel_jit_result(context,0)?SYNTREL_BAD_ARGUMENT:SYNTREL_OUTPUT_SIZE;
    if (request==Request::TooLarge || request==Request::Retry) {
        if (detail::syntrel_jit_result(context,capacity+1)) return SYNTREL_BAD_ARGUMENT;
        if (request==Request::TooLarge) return SYNTREL_OUTPUT_SIZE;
    }
    auto* data=detail::syntrel_jit_result(context,8);
    if (!data) return SYNTREL_OUTPUT_SIZE;
    std::fill_n(data,8,0);
    if (request==Request::Repeat) {
        if (detail::syntrel_jit_result(context,8)) return SYNTREL_BAD_ARGUMENT;
        // The rejected second request must not invalidate the first pointer.
        data[0]=0;
    }
    if (request==Request::Failed || request==Request::BadData) data[0]=1;
    return request==Request::Failed?SYNTREL_DIVIDE_ZERO:SYNTREL_OK;
}
void result_lifetime() {
    NativeEntry entry{};
    entry.name="request_buffer";
    entry.parameters={Type::natural(8)};
    entry.args_bytes=1;
    entry.result=Type::text();
    entry.result_bytes=8;
    entry.blob_runtime=true;
    syntrel_entry_values_fn fn=request_buffer;
    detail::CallTrace outer(bind_trace);
    auto invoke=[&](Request request) {
        auto value=Value::integer(entry.parameters[0],llvm::APInt(8,static_cast<uint8_t>(request)));
        return detail::execute_native(entry,reinterpret_cast<void*>(fn),{value},{},nullptr,nullptr,
                                      32,nullptr,{},bind_trace);
    };
    for (auto request:{Request::Missing,Request::Zero,Request::Repeat,Request::Retry,Request::TooLarge,
                      Request::Failed,Request::BadData}) {
        auto count=calls;
        auto code=request==Request::TooLarge?"E_LIMIT":request==Request::Failed?"E_DIVIDE_ZERO":"E_INTERNAL";
        reject(code,[&]{invoke(request);});
        check(calls==count+1,"failure must not replay native effects");
        check(remote_trace==outer.buffer && detail::CallTrace::current==outer.buffer,"restore caller trace after failure");
        check(invoke(Request::Valid)==Value::blob(Type::text(),""),"fresh result after failure");
        check(calls==count+2 && remote_trace==outer.buffer && detail::CallTrace::current==outer.buffer,
              "restore caller trace after successful retry");
    }
}
void result_boundary() {
    using Wire=std::vector<uint8_t>;
    auto wire=[](const Value& value) {
        NativeEntry entry{};
        entry.parameters={value.type};
        entry.args_bytes=detail::minimum_wire_bytes(value.type);
        return pack_arguments(entry,{value});
    };
    auto receive=[](const Type& type,const Wire& bytes,ExecutionLimits limits,bool exact=true) {
        NativeEntry entry{};
        entry.name="return_wire";
        entry.parameters={Type::bytes()};
        entry.args_bytes=8;
        entry.result=type;
        entry.result_bytes=detail::minimum_wire_bytes(type);
        entry.list_runtime=true;
        syntrel_entry_lists_fn fn=exact?return_wire<true>:return_wire<false>;
        return detail::execute_native(entry,reinterpret_cast<void*>(fn),
            {Value::blob(Type::bytes(),std::string(bytes.begin(),bytes.end()))},limits,nullptr,nullptr,
            exact?std::optional<uint64_t>{4096}:std::nullopt);
    };
    auto text=[](std::string data){return Value::blob(Type::text(),std::move(data));};
    auto item=Value::tuple({numeric::parse_integer("128"),text("😀")});
    auto row=Value::list(Type::list(item.type),{item,item});
    auto rows=Value::list(Type::list(row.type),{row,row});
    auto bytes=wire(rows);
    auto r=rows.resources();
    ExecutionLimits exact;
    exact.blob_bytes=r.max_blob;
    exact.bigint_bits=r.max_bits;
    exact.list_elements=r.max_list;
    exact.blob_live_bytes=r.blob;
    exact.bigint_live_bytes=r.bigint;
    exact.list_live_bytes=r.list;
    check(receive(rows.type,bytes,exact)==rows,"nested result at all six budget boundaries");
    const char* failures[]={
        "native Text/Bytes result exceeds byte budget","native Int result exceeds bit budget",
        "native List result exceeds element budget","native result exceeds Text/Bytes live payload budget",
        "native result exceeds Int live payload budget","native result exceeds List live payload budget"};
    for (int i=0;i<6;++i) {
        auto small=exact;
        if (i==0) --small.blob_bytes;
        if (i==1) --small.bigint_bits;
        if (i==2) --small.list_elements;
        if (i==3) --small.blob_live_bytes;
        if (i==4) --small.bigint_live_bytes;
        if (i==5) --small.list_live_bytes;
        reject("E_LIMIT",[&]{receive(rows.type,bytes,small);},failures[i]);
    }
    check(receive(rows.type,bytes,exact)==rows,"failed decode does not drain the next call");
    // A large fixed array uses heap slots and a fixed wire buffer.
    // Its declared extent is not a dynamic List element count.
    auto array=Type::array(Type::natural(8),4096);
    check(array.indirect_array(),"array fixture uses heap slots");
    auto fixed=exact;
    fixed.list_elements=0;
    fixed.list_live_bytes=list_base_charge(array.elements[0],array.extent);
    check(receive(array,Wire(array.extent,7),fixed,false).items().size()==array.extent,
          "fixed array at slot budget");
    --fixed.list_live_bytes;
    reject("E_LIMIT",[&]{receive(array,Wire(array.extent,7),fixed,false);},failures[5]);
    auto choice=Type::option(Type::text());
    auto absent=Value::variant(choice,0,{});
    auto buffer=wire(absent);
    buffer.push_back(0x55);
    reject("E_INTERNAL",[&]{receive(choice,buffer,exact);},"native result layout mismatch");
    check(receive(choice,buffer,exact,false)==absent,"caller-owned capacity may have untouched suffix");
    auto too_long=wire(text("😀a"));
    reject("E_LIMIT",[&]{receive(Type::text(),too_long,exact);});
    auto split=Value::tuple({text("😀a"),text("")});
    // Total wire length fits the two-field capacity. Only the first
    // individual field exceeds its limit, including on the C ABI path.
    auto capacity_limits=exact;
    capacity_limits.blob_live_bytes=8;
    reject("E_LIMIT",[&]{receive(split.type,wire(split),capacity_limits,false);});
    auto empty=Value::list(Type::list(Type::text()),{text(""),text("")});
    auto tiny=exact;
    tiny.blob_live_bytes=1;
    reject("E_LIMIT",[&]{receive(empty.type,wire(empty),tiny);});
    auto malformed=wire(text("abcd"));
    malformed.back()=0xff;
    reject("E_INTERNAL",[&]{receive(Type::text(),malformed,exact);},"native result is not valid UTF-8");
    // Enough bytes for two one-byte elements, but not two Text headers.
    Wire short_list{2,0,0,0,0,0,0,0,1,2};
    reject("E_INTERNAL",[&]{receive(Type::list(Type::text()),short_list,exact);},"invalid native List result length");
    auto mixed=Value::list(Type::list(choice),{absent,Value::variant(choice,1,{text("ok")})});
    check(receive(mixed.type,wire(mixed),ExecutionLimits{})==mixed,"shortest sum payload is a legal list element");
}
} // namespace

int main() {
    try {
        result_boundary();
        result_lifetime();
        check(!remote_trace && !detail::CallTrace::current,"outer trace released");
        std::cout<<"Native result boundary: "<<checks<<" checks, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr<<"FAILED: "<<e.what()<<'\n';
        return 1;
    }
}
