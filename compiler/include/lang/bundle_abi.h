#ifndef NEW_LANG_BUNDLE_ABI_H
#define NEW_LANG_BUNDLE_ABI_H
#include "lang/process_abi.h"

#define NEW_LANG_BUNDLE_TIMED_SYMBOL "new_lang_bundle_run_timed_v1"
typedef int (*new_lang_bundle_timed_fn)(const new_lang_process_metadata*,new_lang_process_entry_fn,
                                       int,char**,uint32_t);
#define NEW_LANG_BUNDLE_ENTRY_SYMBOL "new_lang_bundle_entry_v1"
#define NEW_LANG_BUNDLE_INFO_SYMBOL "new_lang_bundle_info_v2"

enum { NEW_LANG_BUNDLE_MAX_PROFILES=128, NEW_LANG_BUNDLE_MAX_NAME=64, NEW_LANG_BUNDLE_MAX_CONTRACT=4*1024*1024 };

typedef enum new_lang_bundle_cpu {
    NEW_LANG_BUNDLE_GENERIC=0,
    NEW_LANG_BUNDLE_X86_V3=1,
    NEW_LANG_BUNDLE_ARM_CSSC=2
} new_lang_bundle_cpu;

typedef struct new_lang_bundle_profile {
    new_lang_process_text name,contract;
} new_lang_bundle_profile;

typedef struct new_lang_bundle_index {
    uint32_t count,cpu;
    const new_lang_bundle_profile* profiles;
} new_lang_bundle_index;

typedef struct new_lang_bundle_info {
    uint32_t size,cpu;
    new_lang_bundle_profile profile;
    new_lang_process_metadata process;
} new_lang_bundle_info;

#ifdef __cplusplus
extern "C" {
#endif
extern const new_lang_bundle_index new_lang_bundle_profiles_v2;
extern const uint32_t new_lang_bundle_timeouts_v1[2]; /* wall, output in milliseconds */
#ifdef __cplusplus
}
namespace lang {
constexpr const char* bundle_cpu_suffix(uint32_t cpu) {
    switch (cpu) {
    case NEW_LANG_BUNDLE_GENERIC: return "";
    case NEW_LANG_BUNDLE_X86_V3: return ".x86-64-v3";
    case NEW_LANG_BUNDLE_ARM_CSSC: return ".aarch64-cssc";
    default: return nullptr;
    }
}
}
static_assert(sizeof(void*)!=8 || (sizeof(new_lang_bundle_profile)==32 && sizeof(new_lang_bundle_index)==16 &&
    offsetof(new_lang_bundle_info,process)==40 && sizeof(new_lang_bundle_info)==160));
#endif
#endif
