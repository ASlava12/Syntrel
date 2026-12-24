#pragma once
#include "lang/native_abi.h"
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
inline NativeStatusText native_status_text(int32_t status,std::string_view arithmetic={},std::string_view diagnostic={}) {
    switch (status) {
    case NEW_LANG_OVERFLOW:
        if (arithmetic.empty())
            return {"E_INTERNAL","native overflow without arithmetic site",NativeLocation::None};
        return {"E_OVERFLOW","checked arithmetic overflow for "+std::string(arithmetic),NativeLocation::Site};
    case NEW_LANG_STEP_LIMIT: return {"E_LIMIT","execution step budget exhausted",NativeLocation::Site};
    case NEW_LANG_TASK_LIMIT: return {"E_LIMIT","cannot start scoped workers",NativeLocation::Site};
    case NEW_LANG_STACK_LIMIT: return {"E_LIMIT","insufficient native stack space",NativeLocation::SiteOrEntry};
    case NEW_LANG_DEPTH_LIMIT: return {"E_LIMIT","call depth limit exceeded",NativeLocation::Site};
    case NEW_LANG_DIVIDE_ZERO: return {"E_DIVIDE_ZERO","integer division by zero",NativeLocation::Site};
    case NEW_LANG_NEGATIVE_SHIFT: return {"E_SHIFT","negative shift count",NativeLocation::Site};
    case NEW_LANG_BIGINT_BITS: return {"E_LIMIT","arbitrary Int exceeds bit budget",NativeLocation::SiteOrEntry};
    case NEW_LANG_BIGINT_MEMORY: return {"E_LIMIT","arbitrary Int live payload budget exhausted",NativeLocation::SiteOrEntry};
    case NEW_LANG_BIGINT_CONFIGURATION: return {"E_LIMIT","arbitrary Int bit budget exceeds implementation ceiling",NativeLocation::None};
    case NEW_LANG_VARIANT: return {"E_VARIANT","enum payload does not belong to the active variant",NativeLocation::Site};
    case NEW_LANG_MATCH_FAILURE: return {"E_MATCH","no matching case",NativeLocation::Site};
    case NEW_LANG_PRECONDITION: return {"E_PRECONDITION","function precondition failed",NativeLocation::Site};
    case NEW_LANG_POSTCONDITION: return {"E_POSTCONDITION","function postcondition failed",NativeLocation::Site};
    case NEW_LANG_ASSERTION: return {"E_ASSERT",assertion_description(diagnostic),NativeLocation::Site};
    case NEW_LANG_CONSTRAINT: return {"E_CONSTRAINT","value violates distinct type constraint",NativeLocation::Site};
    case NEW_LANG_INVARIANT: return {"E_INVARIANT","structure invariant failed",NativeLocation::Site};
    case NEW_LANG_INDEX: return {"E_INDEX","sequence index is out of bounds",NativeLocation::Site};
    case NEW_LANG_SLICE_BOUNDS: return {"E_INDEX","slice bound is out of bounds",NativeLocation::Site};
    case NEW_LANG_SLICE_STEP: return {"E_SLICE","slice step must not be zero",NativeLocation::Site};
    case NEW_LANG_PROCESS_ATTEMPT_LIMIT: return {"E_LIMIT","process capture attempt budget exhausted",NativeLocation::Site};
    case NEW_LANG_CHUNK_SIZE: return {"E_ARGUMENT","file chunk size must be positive",NativeLocation::Site};
    case NEW_LANG_FILE_IO_LIMIT: return {"E_LIMIT","file I/O byte budget exhausted",NativeLocation::Site};
    case NEW_LANG_DECIMAL_LIMIT: return {"E_LIMIT","decimal formatting exceeds integer bit budget",NativeLocation::Site};
    case NEW_LANG_BLOB_BYTES: return {"E_LIMIT","Text/Bytes value exceeds byte budget",NativeLocation::SiteOrEntry};
    case NEW_LANG_BLOB_MEMORY: return {"E_LIMIT","Text/Bytes live payload budget exhausted",NativeLocation::SiteOrEntry};
    case NEW_LANG_BLOB_CONFIGURATION: return {"E_LIMIT","Text/Bytes byte budget exceeds implementation ceiling",NativeLocation::None};
    case NEW_LANG_RANGE_STEP: return {"E_RANGE_STEP","range step must not be zero",NativeLocation::Site};
    case NEW_LANG_TEXT_CURSOR: return {"E_INDEX","invalid Text iteration cursor",NativeLocation::Site};
    case NEW_LANG_LIST_ELEMENTS: return {"E_LIMIT","List exceeds element budget",NativeLocation::SiteOrEntry};
    case NEW_LANG_LIST_MEMORY: return {"E_LIMIT","List live payload budget exhausted",NativeLocation::SiteOrEntry};
    case NEW_LANG_LIST_WORK: return {"E_LIMIT","List work budget exhausted",NativeLocation::SiteOrEntry};
    case NEW_LANG_LIST_CONFIGURATION: return {"E_LIMIT","List element budget exceeds implementation ceiling",NativeLocation::None};
    case NEW_LANG_LIST_PHYSICAL: return {"E_LIMIT","native List physical slot storage budget exhausted",NativeLocation::SiteOrEntry};
    case NEW_LANG_HEAP_DEPTH: return {"E_LIMIT","heap ownership depth exceeds implementation ceiling",NativeLocation::SiteOrEntry};
    case NEW_LANG_CONSOLE_LIMIT: return {"E_LIMIT","console I/O byte budget exhausted",NativeLocation::Site};
    case NEW_LANG_CONSOLE_PROTOCOL: return {"E_IO_PROTOCOL","console sink violated the invocation contract",NativeLocation::Site};
    case NEW_LANG_OUTPUT_SIZE: return {"E_ARGUMENT","native result buffer too small",NativeLocation::Entry};
    case NEW_LANG_BAD_ARGUMENT: return {"E_ARGUMENT","invalid native entry argument buffer",NativeLocation::Entry};
    default: return {"E_INTERNAL","unknown or invalid native execution status",NativeLocation::None};
    }
}
}
