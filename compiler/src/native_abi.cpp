#include "lang/call_trace.hpp"
#include "native_call.hpp"
#include "compiler_stack.hpp"
#include "lang/native_status.hpp"
#include "lang/utf8.hpp"
#include <limits>
#include <algorithm>

namespace lang {
namespace {
constexpr auto maximum=std::numeric_limits<std::uint64_t>::max();
std::uint64_t sat_add(std::uint64_t a,std::uint64_t b) {return b>maximum-a?maximum:a+b;}
std::uint64_t sat_mul(std::uint64_t a,std::uint64_t b) {return a && b>maximum/a?maximum:a*b;}
bool stored_kind(const Type& t,TypeKind kind) {
    if (t.kind==kind) return true;
    if (t.is_array() && !t.extent) return false;
    for (const auto& e:t.elements) if (stored_kind(e,kind)) return true;
    return false;
}
unsigned value_bits(const Type& t) { return t==Type::unit()?1:t.bits; }
std::size_t bytes_for(unsigned width) { return (static_cast<std::size_t>(width)+7)/8; }
void append_bits(std::vector<std::uint8_t>& out,const llvm::APInt& bits) {
    auto width=bits.getBitWidth();
    for (std::size_t i=0;i<bytes_for(width);++i) {
        auto offset=static_cast<unsigned>(i*8);
        out.push_back(static_cast<std::uint8_t>(bits.extractBitsAsZExtValue(std::min(8u,width-offset),offset)));
    }
}
llvm::APInt decode_bits(std::span<const std::uint8_t> bytes,unsigned width) {
    if (!width || bytes.size()!=bytes_for(width))
        throw Diagnostic("E_INTERNAL","native result layout mismatch");
    llvm::APInt bits(width,0);
    for (std::size_t i=0;i<bytes.size();++i) {
        auto offset=static_cast<unsigned>(i*8);
        auto count=std::min(8u,width-offset);
        if (static_cast<unsigned>(bytes[i]) >= (1u<<count))
            throw Diagnostic("E_INTERNAL","native result has nonzero padding bits");
        bits.insertBits(bytes[i],offset,count);
    }
    return bits;
}
void append_value(std::vector<std::uint8_t>& bytes,const Value& v) {
    if (v.type.is_list()) {
        auto size=static_cast<std::uint64_t>(v.items().size());
        for (unsigned j=0;j<8;++j) bytes.push_back(static_cast<std::uint8_t>(size>>(8*j)));
        for (const auto& item:v.items()) append_value(bytes,item);
        return;
    }
    if (v.type.is_sum()) {
        append_bits(bytes,v.bits);
        for (const auto& e:v.elements) append_value(bytes,e);
        return;
    }
    if (v.type.is_storage_product()) {
        if (v.items().empty()) bytes.push_back(0);
        for (const auto& e:v.items()) append_value(bytes,e);
        return;
    }
    if (v.type.is_blob()) {
        auto size=static_cast<std::uint64_t>(v.data.size());
        for (unsigned j=0;j<8;++j) bytes.push_back(static_cast<std::uint8_t>(size>>(8*j)));
        bytes.insert(bytes.end(),v.data.begin(),v.data.end());
        return;
    }
    if (v.type.is_big_integer()) {
        auto width=v.bits.getBitWidth();
        for (unsigned j=0;j<4;++j) bytes.push_back(static_cast<std::uint8_t>(width>>(8*j)));
    }
    append_bits(bytes,v.bits);
}
std::uint64_t capacity(const Type& t,unsigned bigint_bits,std::uint64_t blob_bytes,std::uint64_t list_elements=0) {
    if (t.is_list()) return sat_add(8,sat_mul(list_elements,capacity(t.elements[0],bigint_bits,blob_bytes,list_elements)));
    if (t.is_array()) return t.extent?sat_mul(t.extent,capacity(t.elements[0],bigint_bits,blob_bytes,list_elements)):1;
    if (t.is_sum()) {
        std::uint64_t largest=0;
        for (const auto& payload:t.elements) {
            std::uint64_t size=0;
            for (const auto& e:payload.elements) size=sat_add(size,capacity(e,bigint_bits,blob_bytes,list_elements));
            largest=std::max(largest,size);
        }
        return sat_add(4,largest);
    }
    if (t.is_storage_product()) {
        std::uint64_t total=0;
        for (std::size_t i=0;i<t.storage_count();++i) total=sat_add(total,capacity(t.storage_element(i),bigint_bits,blob_bytes,list_elements));
        return total?total:1;
    }
    if (t.is_blob()) return 8+blob_bytes;
    if (t.is_big_integer()) return 4+(static_cast<std::uint64_t>(std::max(1u,bigint_bits))+7)/8;
    return bytes_for(value_bits(t));
}
// Results cross a trust boundary even after the callee reports success.
// Account for the returned tree before allocating each dynamic payload.
void charge_result(std::size_t& remaining,std::size_t amount,const char* message) {
    if (amount==SIZE_MAX || amount>remaining) throw Diagnostic("E_LIMIT",message);
    remaining-=amount;
}
Value decode_value(const compiler_stack::Guard& stack,const Type& t,std::span<const std::uint8_t> bytes,
                   std::size_t& offset,ExecutionLimits& limits) {
    stack.check();
    if (t.is_list()) {
        if (offset>bytes.size() || bytes.size()-offset<8) throw Diagnostic("E_INTERNAL","truncated List length");
        std::uint64_t count=0;
        for (unsigned i=0;i<8;++i) count|=static_cast<std::uint64_t>(bytes[offset+i])<<(8*i);
        offset+=8;
        // Use the smallest possible active variant and divide to avoid
        // overflow. A length alone must never trigger a large reservation.
        if (count>maximum_list_elements || (count && detail::minimum_wire_bytes(t.elements[0])>(bytes.size()-offset)/count))
            throw Diagnostic("E_INTERNAL","invalid native List result length");
        if (count>limits.list_elements) throw Diagnostic("E_LIMIT","native List result exceeds element budget");
        charge_result(limits.list_live_bytes,list_base_charge(t.elements[0],static_cast<std::size_t>(count)),
                      "native result exceeds List live payload budget");
        std::vector<Value> values;
        values.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t i=0;i<count;++i) values.push_back(decode_value(stack,t.elements[0],bytes,offset,limits));
        return Value::list(t,std::move(values));
    }
    if (t.is_sum()) {
        if (offset>bytes.size() || bytes.size()-offset<4) throw Diagnostic("E_INTERNAL","truncated enum tag");
        auto tag=decode_bits(bytes.subspan(offset,4),32).getZExtValue();
        offset+=4;
        if (tag>=t.elements.size()) throw Diagnostic("E_INTERNAL","invalid native enum tag");
        std::vector<Value> elements;
        for (const auto& e:t.elements[tag].elements) elements.push_back(decode_value(stack,e,bytes,offset,limits));
        return Value::variant(t,static_cast<std::uint32_t>(tag),std::move(elements));
    }
    if (t.is_storage_product()) {
        if (!t.storage_count()) {
            if (offset>=bytes.size() || bytes[offset++]!=0) throw Diagnostic("E_INTERNAL","invalid empty product marker");
            return t.is_array()?Value::array(t,{}):Value::product(t,{});
        }
        std::vector<Value> elements;
        if (t.storage_count()>bytes.size()-offset) throw Diagnostic("E_INTERNAL","truncated native aggregate");
        if (t.indirect_array())
            charge_result(limits.list_live_bytes,list_base_charge(t.elements[0],t.extent),
                          "native result exceeds List live payload budget");
        elements.reserve(t.storage_count());
        for (std::size_t i=0;i<t.storage_count();++i) elements.push_back(decode_value(stack,t.storage_element(i),bytes,offset,limits));
        if (t.is_distinct()) {
            if (!t.accepts_range(elements[0].bits)) throw Diagnostic("E_INTERNAL","native result violates distinct type constraint");
            return Value::distinct(t,std::move(elements[0]));
        }
        if (!t.invariants.empty()) {
            std::vector<const Value*> fields;
            for (const auto& v:elements) fields.push_back(&v);
            if (!invariants_hold(t,fields)) throw Diagnostic("E_INTERNAL","native result violates structure invariant");
        }
        return t.is_array()?Value::array(t,std::move(elements)):Value::product(t,std::move(elements));
    }
    if (offset>bytes.size()) throw Diagnostic("E_INTERNAL","native result layout mismatch");
    if (t.is_blob()) {
        if (bytes.size()-offset<8) throw Diagnostic("E_INTERNAL","truncated Text/Bytes length");
        std::uint64_t count=0;
        for (unsigned i=0;i<8;++i) count|=static_cast<std::uint64_t>(bytes[offset+i])<<(8*i);
        offset+=8;
        if (count>maximum_blob_bytes || count>bytes.size()-offset) throw Diagnostic("E_INTERNAL","invalid native Text/Bytes result size");
        if (count>limits.blob_bytes) throw Diagnostic("E_LIMIT","native Text/Bytes result exceeds byte budget");
        charge_result(limits.blob_live_bytes,std::max<std::size_t>(1,static_cast<std::size_t>(count)),
                      "native result exceeds Text/Bytes live payload budget");
        std::string data(reinterpret_cast<const char*>(bytes.data()+offset),static_cast<std::size_t>(count));
        offset+=static_cast<std::size_t>(count);
        if (t.is_text() && !utf8::valid(data)) throw Diagnostic("E_INTERNAL","native result is not valid UTF-8");
        return Value::blob(t,std::move(data));
    }
    unsigned width=value_bits(t);
    if (t.is_big_integer()) {
        if (bytes.size()-offset<4) throw Diagnostic("E_INTERNAL","truncated arbitrary Int result");
        width=0;
        for (unsigned i=0;i<4;++i) width|=static_cast<unsigned>(bytes[offset+i])<<(8*i);
        offset+=4;
        if (!width || width>maximum_bigint_bits) throw Diagnostic("E_INTERNAL","invalid arbitrary Int result width");
    }
    auto count=bytes_for(width);
    if (count>bytes.size()-offset) throw Diagnostic("E_INTERNAL","truncated native result");
    if (t.is_big_integer()) {
        if (width>limits.bigint_bits) throw Diagnostic("E_LIMIT","native Int result exceeds bit budget");
        charge_result(limits.bigint_live_bytes,((static_cast<std::size_t>(width)-1)/64+1)*8,
                      "native result exceeds Int live payload budget");
    }
    auto bits=decode_bits(bytes.subspan(offset,count),width);
    offset+=count;
    Value value{t,std::move(bits)};
    if (!value.well_formed()) throw Diagnostic("E_INTERNAL","noncanonical native result");
    return value;
}

}
static void check_identity_abi(const NativeEntry& entry) {
    if (entry.result.contains_callable() || std::any_of(entry.parameters.begin(),entry.parameters.end(),[](const Type& t){return t.contains_callable();}))
        throw Diagnostic("E_ABI","function values cannot cross the current packed entry ABI",entry.span);
    if (entry.result.contains_shared() || std::any_of(entry.parameters.begin(),entry.parameters.end(),[](const Type& t){return t.contains_shared();}))
        throw Diagnostic("E_ABI","Shared identity cannot cross the current packed entry ABI; use a snapshot or scalar instead",entry.span);
}
std::vector<std::uint8_t> pack_arguments(const NativeEntry& entry,const std::vector<Value>& arguments,std::uint64_t max_wire_bytes) {
    check_identity_abi(entry);
    if (arguments.size()!=entry.parameters.size())
        throw Diagnostic("E_ARGUMENT","wrong argument count for "+entry.name,entry.span);
    std::vector<std::uint8_t> bytes;
    if (entry.args_bytes>std::numeric_limits<std::size_t>::max())
        throw Diagnostic("E_LIMIT","argument buffer exceeds host capacity");
    bool dynamic=false;
    std::uint64_t wire_size=0;
    for (std::size_t i=0;i<arguments.size();++i) {
        const auto& value=arguments[i];
        if (value.type!=entry.parameters[i] || !value.well_formed())
            throw Diagnostic("E_ARGUMENT","invalid value for parameter "+std::to_string(i+1)
                +" of "+entry.name+"; expected "+entry.parameters[i].str(),entry.span);
        dynamic|=value.type.variable_encoding();
        wire_size=sat_add(wire_size,value.resources().wire_bytes);
    }
    if (wire_size==maximum || wire_size>bytes.max_size() || wire_size>max_wire_bytes)
        throw Diagnostic("E_LIMIT","native argument wire buffer exceeds host capacity budget",entry.span);
    bytes.reserve(static_cast<std::size_t>(wire_size));
    for (const auto& v:arguments) append_value(bytes,v);
    if (bytes.size()!=wire_size) throw Diagnostic("E_INTERNAL","native argument wire size mismatch");
    if ((!dynamic && bytes.size()!=entry.args_bytes) || (dynamic && bytes.size()<entry.args_bytes))
        throw Diagnostic("E_INTERNAL","native argument layout mismatch");
    return bytes;
}
std::uint64_t native_result_capacity(const NativeEntry& entry,unsigned bigint_bits,std::uint64_t bigint_live_bytes,
                                     std::uint64_t blob_bytes,std::uint64_t blob_live_bytes,
                                     std::uint64_t list_elements,std::uint64_t list_live_bytes) {
    check_identity_abi(entry);
    if (!entry.result.variable_encoding()) return entry.result_bytes;
    if (bigint_bits>maximum_bigint_bits)
        throw Diagnostic("E_LIMIT","arbitrary Int bit budget exceeds implementation ceiling");
    if (blob_bytes>maximum_blob_bytes)
        throw Diagnostic("E_LIMIT","Text/Bytes byte budget exceeds implementation ceiling");
    if (list_elements>maximum_list_elements)
        throw Diagnostic("E_LIMIT","List element budget exceeds implementation ceiling");
    if (entry.result.list_leaves()) {
        auto shape=capacity(entry.result,bigint_bits,blob_bytes,list_elements);
        auto bound=sat_add(capacity(entry.result,0,0),list_live_bytes);
        // List slot charge covers all nested fixed bytes, tags and dynamic
        // headers. Int/blob payload bytes have their own independent limits.
        if (stored_kind(entry.result,TypeKind::BigInt)) bound=sat_add(bound,bigint_live_bytes);
        if (stored_kind(entry.result,TypeKind::Text) || stored_kind(entry.result,TypeKind::Bytes))
            bound=sat_add(bound,blob_live_bytes);
        return std::min(shape,bound);
    }
    auto maximum=capacity(entry.result,bigint_bits,blob_bytes);
    auto baseline=capacity(entry.result,0,0);
    if (!entry.result.blob_leaves()) {
        if (!entry.result.bigint_leaves()) return maximum;
        return baseline+std::min(maximum-baseline,bigint_live_bytes);
    }
    // Independent upper bounds on the active dynamic payload. Do not
    // subtract maxima of different sum branches from one another.
    auto big_payload=entry.result.bigint_leaves()*((static_cast<std::uint64_t>(bigint_bits)+7)/8);
    auto blob_payload=sat_mul(entry.result.blob_leaves(),blob_bytes);
    return std::min(maximum,sat_add(sat_add(baseline,std::min(big_payload,bigint_live_bytes)),std::min(blob_payload,blob_live_bytes)));
}
static Value decode_result(const NativeEntry& entry,std::span<const std::uint8_t> bytes,
                           const ExecutionLimits& limits,bool exact) {
    check_identity_abi(entry);
    if (!entry.result.variable_encoding() && bytes.size()!=entry.result_bytes)
        throw Diagnostic("E_INTERNAL","native result layout mismatch");
    // Only the private decode can restart. The native call has already
    // finished and its result buffer stays immutable across attempts.
    return compiler_stack::run([&] {
        std::size_t offset=0;
        auto remaining=limits;
        auto value=decode_value(compiler_stack::Guard{},entry.result,bytes,offset,remaining);
        if ((exact || !entry.result.variable_encoding()) && offset!=bytes.size())
            throw Diagnostic("E_INTERNAL","native result layout mismatch");
        return value;
    });
}
Value unpack_result(const NativeEntry& entry,std::span<const std::uint8_t> bytes) {
    // The public C ABI accepts a capacity buffer with unused tail space.
    return decode_result(entry,bytes,ExecutionLimits::application(),false);
}
[[noreturn]] void native_failure(const NativeEntry& entry,std::int32_t status,std::uint32_t site) {
    if (site>entry.sites.size()) throw Diagnostic("E_INTERNAL","invalid native diagnostic site");
    const NativeSite* detail=site?&entry.sites[site-1]:nullptr;
    Span span=detail?detail->span:Span{};
    auto text=native_status_text(status,detail && detail->arithmetic?detail->arithmetic->str():std::string{},
        detail?std::string_view(detail->diagnostic):std::string_view{});
    if (status==SYNTREL_INDEX || status==SYNTREL_LIST_WORK ||
        status==SYNTREL_BLOB_BYTES || status==SYNTREL_BLOB_MEMORY ||
        status==SYNTREL_LIST_MEMORY || status==SYNTREL_BIGINT_MEMORY)
        text.message+=lang::detail::ProcessFailure::describe();
    if (text.location==NativeLocation::Entry || (text.location==NativeLocation::SiteOrEntry && !detail)) span=entry.span;
    if (text.location==NativeLocation::None) span={};
    std::vector<RelatedSpan> related;
    if (status==SYNTREL_INDEX && detail) {
        auto caller=detail::ProcessFailure::index_origin();
        if (caller && caller<=entry.sites.size()) {
            const auto& site=entry.sites[caller-1];
            related.push_back({lang::detail::ProcessFailure::index_label(),site.span});
            if (site.diagnostic==index_calculation_tag)
                related.insert(related.end(),site.list_notes.begin(),site.list_notes.end());
        }
    }
    if (detail && detail->diagnostic.empty() &&
        (status==SYNTREL_LIST_ELEMENTS || detail::ProcessFailure::live_denial())) {
        auto notes=detail->list_hints(false);
        related.assign(notes.begin(),notes.end());
    }
    if (status==SYNTREL_LIST_WORK && detail) {
        auto mode=detail::ProcessFailure::work_mode();
        if (mode==detail::CostKind::DetachShared || mode==detail::CostKind::DetachNonlocal ||
            mode==detail::CostKind::Materialize) {
            auto notes=detail->list_hints(mode==detail::CostKind::DetachNonlocal);
            related.assign(notes.begin(),notes.end());
            auto caller=detail::ProcessFailure::work_caller();
            if (detail->diagnostic.starts_with(list_parameter_tag) && caller && caller<=entry.sites.size())
                related.push_back({"argument passed here",entry.sites[caller-1].span});
        }
    }
    lang::detail::CallTrace::visit([&](uint32_t id,const char* label) {
        if (!id || id>entry.sites.size()) throw Diagnostic("E_INTERNAL","invalid native caller site");
        related.push_back({label,entry.sites[id-1].span});
    });
    throw Diagnostic(text.code,std::move(text.message),std::move(span),std::move(related));
}
namespace detail {
std::uint64_t minimum_wire_bytes(const Type& t) {
    if (t.is_list()) return 8;
    if (t.is_array()) {
        if (!t.extent) return 1;
        auto stride=minimum_wire_bytes(t.elements[0]);
        if (stride>PTRDIFF_MAX/t.extent) throw Diagnostic("E_LIMIT","array wire size exceeds address space");
        return stride*t.extent;
    }
    if (t.is_shared() || t.is_callable()) throw Diagnostic("E_ABI","identity/callable has no packed encoding");
    if (t.is_sum()) {
        std::uint64_t smallest=std::numeric_limits<std::uint64_t>::max();
        for (const auto& payload:t.elements) {
            std::uint64_t size=0;
            for (const auto& field:payload.elements) {
                auto bytes=minimum_wire_bytes(field);
                if (bytes>PTRDIFF_MAX-4-size) throw Diagnostic("E_LIMIT","variant wire size exceeds address space");
                size+=bytes;
            }
            smallest=std::min(smallest,size);
        }
        return 4+smallest;
    }
    if (t.is_storage_product()) {
        std::uint64_t total=0;
        for (const auto& field:t.elements) {
            auto bytes=minimum_wire_bytes(field);
            if (bytes>PTRDIFF_MAX-total) throw Diagnostic("E_LIMIT","product wire size exceeds address space");
            total+=bytes;
        }
        return total?total:1; // empty nominal product has a canonical zero-byte value marker
    }
    if (t.is_blob()) return 8;
    return t.is_big_integer()?5:(static_cast<std::uint64_t>(value_bits(t))+7)/8;
}
const char* native_entry_symbol(const NativeEntry& entry) {
    if (entry.io_runtime) return "syntrel_entry_io";
    if (entry.list_runtime) return "syntrel_entry_lists";
    if (entry.blob_runtime) return "syntrel_entry_values";
    if (entry.bigint_runtime) return "syntrel_entry_big";
    return "syntrel_entry";
}

static std::string_view artifact_text(const syntrel_process_text& text) {
    if (!text.size) return {};
    if (!text.data || text.size>4*1024*1024)
        throw Diagnostic("E_COMPONENT_ABI","invalid component diagnostic text");
    return {text.data,static_cast<std::size_t>(text.size)};
}
[[noreturn]] static void artifact_failure(const syntrel_process_site& entry,
        std::span<const syntrel_process_site> sites,std::int32_t status,std::uint32_t site) {
    if (site>sites.size()) throw Diagnostic("E_COMPONENT_ABI","invalid component diagnostic site");
    const auto* detail=site?&sites[site-1]:nullptr;
    auto text=native_status_text(status,detail?artifact_text(detail->arithmetic):std::string_view{},
        detail?artifact_text(detail->diagnostic):std::string_view{});
    if (text.location==NativeLocation::Entry || (text.location==NativeLocation::SiteOrEntry && !detail)) detail=&entry;
    auto location=[&](const syntrel_process_site& frame,const char* prefix) {
        if (!frame.file.size) return;
        text.message+=prefix;
        text.message+=artifact_text(frame.file);
        if (frame.line) text.message+=":"+std::to_string(frame.line)+":"+std::to_string(frame.column);
        else text.message+=":"+std::to_string(frame.begin);
    };
    if (detail && text.location!=NativeLocation::None) location(*detail,"\n  at ");
    CallTrace::visit([&](std::uint32_t id,const char* label) {
        if (!id || id>sites.size()) throw Diagnostic("E_COMPONENT_ABI","invalid component caller site");
        location(sites[id-1],("\n  "+std::string(label)+": ").c_str());
    });
    throw Diagnostic(text.code,std::move(text.message));
}
// The context lives on the calling thread for a single invocation. ORC
// measures the final value before calling back, with no replay of effects.
struct JitResult {
    std::vector<std::uint8_t>& bytes;
    std::uint64_t limit;
    enum class State { Fresh, Ready, OverLimit, AllocationFailed, Invalid };
    State state{State::Fresh};
};
extern "C" std::uint8_t* syntrel_jit_result(void* context,std::uint64_t size) noexcept {
    if (!context) return nullptr;
    auto& result=*static_cast<JitResult*>(context);
    using State=JitResult::State;
    if (result.state!=State::Fresh || !size) {
        result.state=State::Invalid;
        return nullptr;
    }
    if (size>result.limit || size>result.bytes.max_size()) {
        result.state=State::OverLimit;
        return nullptr;
    }
    try { result.bytes.resize(static_cast<std::size_t>(size)); }
    catch (...) { result.state=State::AllocationFailed; return nullptr; }
    result.state=State::Ready;
    return result.bytes.data();
}
Value execute_native(const NativeEntry& info,void* address,const std::vector<Value>& arguments,
                     ExecutionLimits limits,ExecutionMetrics* metrics,const syntrel_console_sink* sink,
                     std::optional<std::uint64_t> jit_limit,
                     const syntrel_process_site* artifact_entry,std::span<const syntrel_process_site> artifact_sites,
                     TraceExchange exchange) {
    if (metrics) *metrics={};
    if (!limits.call_depth) throw Diagnostic("E_LIMIT","call depth limit exceeded");
    if (limits.bigint_bits>maximum_bigint_bits)
        throw Diagnostic("E_LIMIT","arbitrary Int bit budget exceeds implementation ceiling");
    if (limits.blob_bytes>maximum_blob_bytes)
        throw Diagnostic("E_LIMIT","Text/Bytes byte budget exceeds implementation ceiling");
    if (limits.list_elements>maximum_list_elements)
        throw Diagnostic("E_LIMIT","List element budget exceeds implementation ceiling");
    auto input=pack_arguments(info,arguments);
    std::vector<std::uint8_t> output;
    JitResult result{output,std::min(jit_limit.value_or(host_wire_limit),host_wire_limit)};
    const bool deferred=jit_limit && info.result.variable_encoding();
    auto capacity=deferred?result.limit:native_result_capacity(info,limits.bigint_bits,limits.bigint_live_bytes,
        limits.blob_bytes,limits.blob_live_bytes,limits.list_elements,limits.list_live_bytes);
    if (capacity>output.max_size() || capacity>result.limit || info.result_bytes>result.limit)
        throw Diagnostic("E_LIMIT","native result wire buffer exceeds host capacity budget",info.span);
    if (!deferred) {
        try {output.resize(static_cast<std::size_t>(capacity));}
        catch (const std::bad_alloc&) {throw Diagnostic("E_LIMIT","cannot allocate native result wire buffer",info.span);}
    }
    auto* destination=deferred?reinterpret_cast<std::uint8_t*>(&result):output.data();
    std::uint32_t site=0;
    CallTrace trace(exchange);
    std::uint64_t peak=0,blob_peak=0,list_peak=0,list_work=0,io_written=0;
    int32_t code;
    if (info.io_runtime)
        code=reinterpret_cast<syntrel_entry_io_fn>(address)(input.data(),input.size(),destination,capacity,limits.steps,limits.call_depth,
                        limits.bigint_bits,limits.bigint_live_bytes,limits.blob_bytes,limits.blob_live_bytes,
                        limits.list_elements,limits.list_live_bytes,limits.list_work_bytes,
                        metrics?&peak:nullptr,metrics?&blob_peak:nullptr,metrics?&list_peak:nullptr,
                        metrics?&list_work:nullptr,sink,limits.io_bytes,metrics?&io_written:nullptr,&site);
    else if (info.list_runtime)
        code=reinterpret_cast<syntrel_entry_lists_fn>(address)(input.data(),input.size(),destination,capacity,limits.steps,limits.call_depth,
                           limits.bigint_bits,limits.bigint_live_bytes,limits.blob_bytes,limits.blob_live_bytes,
                           limits.list_elements,limits.list_live_bytes,limits.list_work_bytes,
                           metrics?&peak:nullptr,metrics?&blob_peak:nullptr,metrics?&list_peak:nullptr,
                           metrics?&list_work:nullptr,&site);
    else if (info.blob_runtime)
        code=reinterpret_cast<syntrel_entry_values_fn>(address)(input.data(),input.size(),destination,capacity,limits.steps,limits.call_depth,
                           limits.bigint_bits,limits.bigint_live_bytes,limits.blob_bytes,limits.blob_live_bytes,
                           metrics?&peak:nullptr,metrics?&blob_peak:nullptr,&site);
    else if (info.bigint_runtime)
        code=reinterpret_cast<syntrel_entry_big_fn>(address)(input.data(),input.size(),destination,capacity,limits.steps,limits.call_depth,
                           limits.bigint_bits,limits.bigint_live_bytes,metrics?&peak:nullptr,&site);
    else
        code=reinterpret_cast<syntrel_entry_fn>(address)(input.data(),input.size(),destination,capacity,limits.steps,limits.call_depth,&site);
    if (metrics) {
        metrics->peak_bigint_bytes=static_cast<std::size_t>(peak);
        metrics->peak_blob_bytes=static_cast<std::size_t>(blob_peak);
        metrics->peak_list_bytes=static_cast<std::size_t>(list_peak);
        metrics->list_work_bytes=static_cast<std::size_t>(list_work);
        metrics->io_written_bytes=io_written;
    }
    if (deferred && (result.state==JitResult::State::Invalid ||
                     (code==SYNTREL_OK && result.state!=JitResult::State::Ready)))
        throw Diagnostic("E_INTERNAL","invalid JIT result buffer request",info.span);
    if (code!=SYNTREL_OK) {
        if (deferred && code==SYNTREL_OUTPUT_SIZE)
            throw Diagnostic("E_LIMIT",result.state==JitResult::State::AllocationFailed?"cannot allocate native result wire buffer":
                             "native result wire buffer exceeds host capacity budget",info.span);
        if (artifact_entry) artifact_failure(*artifact_entry,artifact_sites,code,site);
        native_failure(info,code,site);
    }
    if (site) throw Diagnostic("E_INTERNAL","successful native entry returned an error site");
    // The JIT requested exactly the encoded length. Only the caller-owned
    // variable-size ABI permits a suffix beyond the active result.
    return decode_result(info,output,limits,deferred);
}}
} // namespace lang
