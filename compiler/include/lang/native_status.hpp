#pragma once
#include "lang/native_abi.h"
#include "lang/data_profile.hpp"
#include <array>
#include <charconv>
#include <string>
#include <string_view>

namespace lang {
enum class NativeLocation {None,Site,Entry,SiteOrEntry};
struct NativeStatusText {
    const char* code;
    std::string message;
    NativeLocation location;
};
inline std::string assertion_description(std::string_view message) {
    std::string description="assertion failed";
    if (!message.empty()) {
        description+=": ";
        constexpr char hex[]="0123456789abcdef";
        for (unsigned char c:message) {
            if (c<32 || c==127) {
                description+="\\x";
                description+=hex[c>>4];
                description+=hex[c&15];
            } else description+=static_cast<char>(c);
        }
    }
    return description;
}
// A site tag, not a new ABI status. Old objects without metadata keep
// the generic bounds message. Only a failing bounds check uses this hint.
inline constexpr std::string_view index_calculation_tag="index-calculation-v1\n";
inline constexpr std::string_view list_owner_tag="list-owner-v1\n";
inline constexpr std::string_view list_uses_tag="list-uses-v1\n";
// One source operation may detach for either reason on successive calls.
// Length-frame the optional origin so no source path is a delimiter.
inline constexpr std::string_view list_parameter_tag="list-parameter-v2\n";
inline constexpr std::string_view forwarding_tag="list-forward-v2\n";
inline std::size_t cost_number(std::string_view& raw) noexcept {
    if (raw.empty()) return 0;
    std::size_t value{};
    auto end=raw.data()+raw.size();
    auto [p,ec]=std::from_chars(raw.data(),end,value);
    if (ec!=std::errc{} || p==end || *p!='\n') {raw={};return 0;}
    raw.remove_prefix(p-raw.data()+1);
    return value;
}
// The profiled frame saves the displaced site, so recursive calls need
// neither dynamic allocations nor an unbounded thread-local stack.
struct CostCallers {
    std::array<uint32_t,detail::cost_call_depth> sites{};
    // A library call (zero) preserves the display site but breaks the
    // forwarding chain. Its argument indices belong to a different call.
    uint32_t nearest{};
    uint64_t push(uint32_t site) noexcept {
        auto old=(uint64_t(nearest)<<32)|sites.back();
        if (site) nearest=site;
        for (auto i=sites.size()-1;i;i--) sites[i]=sites[i-1];
        sites[0]=site;
        return old;
    }
    void pop(uint64_t old) noexcept {
        nearest=static_cast<uint32_t>(old>>32);
        for (std::size_t i=1;i<sites.size();++i) sites[i-1]=sites[i];
        sites.back()=static_cast<uint32_t>(old);
    }
    template<class Lookup>
    uint32_t origin(std::string_view raw,Lookup lookup) const {
        if (!sites.front() || !raw.starts_with(list_parameter_tag)) return nearest;
        raw.remove_prefix(list_parameter_tag.size());
        auto arg=cost_number(raw);
        std::size_t i=0;
        while (arg) {
            auto mapping=lookup(sites[i]);
            if (!mapping.starts_with(forwarding_tag)) break;
            mapping.remove_prefix(forwarding_tag.size());
            auto count=cost_number(mapping);
            std::size_t next=0;
            while (!mapping.empty()) {
                auto input=cost_number(mapping);
                auto parameter=cost_number(mapping);
                if (input==arg) {next=parameter;break;}
            }
            if (!next || i+1==sites.size() || !sites[i+1])
                return sites[i]+(arg<=count?static_cast<uint32_t>(arg):0);
            arg=next;
            ++i;
        }
        return sites[i];
    }
};
inline constexpr std::string_view list_origin_tag="list-origin-v1\n";
inline std::string_view list_hints(std::string_view raw,detail::CostKind mode) {
    using K=detail::CostKind;
    if (raw.starts_with(list_parameter_tag)) {
        raw.remove_prefix(list_parameter_tag.size());
        if (!cost_number(raw)) return {};
    }
    if (raw.starts_with(list_origin_tag)) {
        raw.remove_prefix(list_origin_tag.size());
        std::size_t length{};
        auto end=raw.data()+raw.size();
        auto [p,ec]=std::from_chars(raw.data(),end,length);
        if (ec!=std::errc{} || p==end || *p!='\n') return {};
        raw.remove_prefix(p-raw.data()+1);
        if (length>raw.size()) return {};
        if (mode==K::DetachNonlocal) return raw.substr(0,length);
        raw.remove_prefix(length);
    }
    if (mode==K::DetachShared && raw.starts_with(list_owner_tag)) return raw.substr(list_owner_tag.size());
    if (mode==K::Materialize && raw.starts_with(list_uses_tag)) return raw.substr(list_uses_tag.size());
    return {};
}
inline constexpr std::string_view text_bounds_site="Text";
inline std::string sequence_bounds_message(bool slice,bool text) {
    std::string message=slice?"slice bound is out of bounds":"sequence index is out of bounds";
    if (text) message+=slice?
        ". Text slice bounds count Unicode scalars. Use scalar_length() for the end of the text. byte_length() counts UTF-8 bytes":
        ". Text indices count Unicode scalars. Use an index from 0 up to but excluding scalar_length(). byte_length() counts UTF-8 bytes";
    return message;
}
inline NativeStatusText native_status_text(int32_t status,std::string_view arithmetic={},std::string_view diagnostic={}) {
    switch (status) {
    case SYNTREL_OVERFLOW:
        if (arithmetic.empty())
            return {"E_INTERNAL","native overflow without arithmetic site",NativeLocation::None};
        return {"E_OVERFLOW","checked arithmetic overflow for "+std::string(arithmetic),NativeLocation::Site};
    case SYNTREL_STEP_LIMIT: return {"E_LIMIT","execution step budget exhausted",NativeLocation::Site};
    case SYNTREL_TASK_LIMIT: return {"E_LIMIT","cannot start scoped workers",NativeLocation::Site};
    case SYNTREL_STACK_LIMIT: return {"E_LIMIT","insufficient native stack space",NativeLocation::SiteOrEntry};
    case SYNTREL_DEPTH_LIMIT: return {"E_LIMIT","call depth limit exceeded",NativeLocation::Site};
    case SYNTREL_DIVIDE_ZERO: return {"E_DIVIDE_ZERO","integer division by zero",NativeLocation::Site};
    case SYNTREL_NEGATIVE_SHIFT: return {"E_SHIFT","negative shift count",NativeLocation::Site};
    case SYNTREL_BIGINT_BITS: return {"E_LIMIT","arbitrary Int exceeds bit budget",NativeLocation::SiteOrEntry};
    case SYNTREL_BIGINT_MEMORY: return {"E_LIMIT","arbitrary Int live payload budget exhausted",NativeLocation::SiteOrEntry};
    case SYNTREL_BIGINT_CONFIGURATION: return {"E_LIMIT","arbitrary Int bit budget exceeds implementation ceiling",NativeLocation::None};
    case SYNTREL_VARIANT: return {"E_VARIANT","enum payload does not belong to the active variant",NativeLocation::Site};
    case SYNTREL_MATCH_FAILURE: return {"E_MATCH","no matching case",NativeLocation::Site};
    case SYNTREL_PRECONDITION: return {"E_PRECONDITION","function precondition failed",NativeLocation::Site};
    case SYNTREL_POSTCONDITION: return {"E_POSTCONDITION","function postcondition failed",NativeLocation::Site};
    case SYNTREL_ASSERTION: return {"E_ASSERT",assertion_description(diagnostic),NativeLocation::Site};
    case SYNTREL_CONSTRAINT: return {"E_CONSTRAINT","value violates distinct type constraint",NativeLocation::Site};
    case SYNTREL_INVARIANT: return {"E_INVARIANT","structure invariant failed",NativeLocation::Site};
    case SYNTREL_INDEX: return {"E_INDEX",sequence_bounds_message(false,diagnostic==text_bounds_site),NativeLocation::Site};
    case SYNTREL_SLICE_BOUNDS: return {"E_INDEX",sequence_bounds_message(true,diagnostic==text_bounds_site),NativeLocation::Site};
    case SYNTREL_SLICE_STEP: return {"E_SLICE","slice step must not be zero",NativeLocation::Site};
    case SYNTREL_PROCESS_ATTEMPT_LIMIT: return {"E_LIMIT","process capture attempt budget exhausted",NativeLocation::Site};
    case SYNTREL_CHUNK_SIZE: return {"E_ARGUMENT","file chunk size must be positive",NativeLocation::Site};
    case SYNTREL_FILE_IO_LIMIT: return {"E_LIMIT","file I/O byte budget exhausted",NativeLocation::Site};
    case SYNTREL_DECIMAL_LIMIT: return {"E_LIMIT","decimal formatting exceeds integer bit budget",NativeLocation::Site};
    case SYNTREL_BLOB_BYTES: return {"E_LIMIT","Text/Bytes value exceeds byte budget",NativeLocation::SiteOrEntry};
    case SYNTREL_BLOB_MEMORY: return {"E_LIMIT","Text/Bytes live payload budget exhausted",NativeLocation::SiteOrEntry};
    case SYNTREL_BLOB_CONFIGURATION: return {"E_LIMIT","Text/Bytes byte budget exceeds implementation ceiling",NativeLocation::None};
    case SYNTREL_RANGE_STEP: return {"E_RANGE_STEP","range step must not be zero",NativeLocation::Site};
    case SYNTREL_TEXT_CURSOR: return {"E_INDEX","invalid Text iteration cursor",NativeLocation::Site};
    case SYNTREL_LIST_ELEMENTS: return {"E_LIMIT","List exceeds element budget",NativeLocation::SiteOrEntry};
    case SYNTREL_LIST_MEMORY: return {"E_LIMIT","List live payload budget exhausted",NativeLocation::SiteOrEntry};
    case SYNTREL_LIST_WORK: return {"E_LIMIT","List work budget exhausted",NativeLocation::SiteOrEntry};
    case SYNTREL_LIST_CONFIGURATION: return {"E_LIMIT","List element budget exceeds implementation ceiling",NativeLocation::None};
    case SYNTREL_LIST_PHYSICAL: return {"E_LIMIT","native List physical slot storage budget exhausted",NativeLocation::SiteOrEntry};
    case SYNTREL_HEAP_DEPTH: return {"E_LIMIT","heap ownership depth exceeds implementation ceiling",NativeLocation::SiteOrEntry};
    case SYNTREL_CONSOLE_LIMIT: return {"E_LIMIT","console I/O byte budget exhausted",NativeLocation::Site};
    case SYNTREL_CONSOLE_PROTOCOL: return {"E_IO_PROTOCOL","console sink violated the invocation contract",NativeLocation::Site};
    case SYNTREL_OUTPUT_SIZE: return {"E_ARGUMENT","native result buffer too small",NativeLocation::Entry};
    case SYNTREL_BAD_ARGUMENT: return {"E_ARGUMENT","invalid native entry argument buffer",NativeLocation::Entry};
    default: return {"E_INTERNAL","unknown or invalid native execution status",NativeLocation::None};
    }
}
}
