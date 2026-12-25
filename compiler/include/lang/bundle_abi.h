#ifndef SYNTREL_BUNDLE_ABI_H
#define SYNTREL_BUNDLE_ABI_H
#include "lang/process_abi.h"

#define SYNTREL_BUNDLE_TIMED_SYMBOL "syntrel_bundle_run_timed_v1"
typedef int (*syntrel_bundle_timed_fn)(const syntrel_process_metadata*,syntrel_process_entry_fn,
                                       int,char**,uint32_t);
#define SYNTREL_BUNDLE_ENTRY_SYMBOL "syntrel_bundle_entry_v1"
#define SYNTREL_BUNDLE_INFO_SYMBOL "syntrel_bundle_info_v2"

enum { SYNTREL_BUNDLE_MAX_PROFILES=128, SYNTREL_BUNDLE_MAX_NAME=64, SYNTREL_BUNDLE_MAX_CONTRACT=4*1024*1024 };

typedef enum syntrel_bundle_cpu {
    SYNTREL_BUNDLE_GENERIC=0,
    SYNTREL_BUNDLE_X86_V3=1,
    SYNTREL_BUNDLE_ARM_CSSC=2
} syntrel_bundle_cpu;

typedef struct syntrel_bundle_profile {
    syntrel_process_text name,contract;
} syntrel_bundle_profile;

typedef struct syntrel_bundle_index {
    uint32_t count,cpu;
    const syntrel_bundle_profile* profiles;
} syntrel_bundle_index;

typedef struct syntrel_bundle_info {
    uint32_t size,cpu;
    syntrel_bundle_profile profile;
    syntrel_process_metadata process;
} syntrel_bundle_info;

#ifdef __cplusplus
extern "C" {
#endif
extern const syntrel_bundle_index syntrel_bundle_profiles_v2;
extern const uint32_t syntrel_bundle_timeouts_v1[2]; /* wall, output in milliseconds */
#ifdef __cplusplus
}
namespace lang {
constexpr const char* bundle_cpu_suffix(uint32_t cpu) {
    switch (cpu) {
    case SYNTREL_BUNDLE_GENERIC: return "";
    case SYNTREL_BUNDLE_X86_V3: return ".x86-64-v3";
    case SYNTREL_BUNDLE_ARM_CSSC: return ".aarch64-cssc";
    default: return nullptr;
    }
}
}
static_assert(sizeof(void*)!=8 || (sizeof(syntrel_bundle_profile)==32 && sizeof(syntrel_bundle_index)==16 &&
    offsetof(syntrel_bundle_info,process)==40 && sizeof(syntrel_bundle_info)==160));
#endif
#endif
