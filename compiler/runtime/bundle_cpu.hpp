#pragma once
#include "lang/bundle_abi.h"

#if defined(__linux__) && defined(__x86_64__)
#include <cpuid.h>
#elif defined(__linux__) && defined(__aarch64__)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#elif defined(__APPLE__) && defined(__aarch64__)
#include <sys/sysctl.h>
#endif

namespace lang {
inline bool supports_bundle_cpu(uint32_t cpu) {
    if (cpu==NEW_LANG_BUNDLE_GENERIC) return true;
#if defined(__linux__) && defined(__x86_64__)
    if (cpu!=NEW_LANG_BUNDLE_X86_V3) return false;
    unsigned eax,ebx,ecx,edx;
    // v2 and v3 features carried by basic CPUID leaf 1. OSXSAVE makes
    // XGETBV legal. The result still has to enable XMM and YMM state.
    constexpr unsigned leaf1=bit_SSE3|bit_SSSE3|bit_FMA|bit_CMPXCHG16B|bit_SSE4_1|bit_SSE4_2
        |bit_MOVBE|bit_POPCNT|bit_XSAVE|bit_OSXSAVE|bit_AVX|bit_F16C;
    if (!__get_cpuid(1,&eax,&ebx,&ecx,&edx) || (ecx&leaf1)!=leaf1) return false;
    constexpr unsigned leaf7=bit_BMI|bit_AVX2|bit_BMI2;
    if (!__get_cpuid_count(7,0,&eax,&ebx,&ecx,&edx) || (ebx&leaf7)!=leaf7) return false;
    constexpr unsigned lahf_sahf=1u<<0, lzcnt=1u<<5;
    constexpr unsigned extended=lahf_sahf|lzcnt;
    if (!__get_cpuid(0x80000001u,&eax,&ebx,&ecx,&edx) || (ecx&extended)!=extended) return false;
    __asm__ volatile("xgetbv":"=a"(eax),"=d"(edx):"c"(0u));
    constexpr unsigned xmm_ymm=0x6;
    return (eax&xmm_ymm)==xmm_ymm;
#elif defined(__linux__) && defined(__aarch64__)
    if (cpu!=NEW_LANG_BUNDLE_ARM_CSSC) return false;
    // Linux UAPI allocates AT_HWCAP2 bit 34 to CSSC. Older headers
    // may omit the spelling even when the running kernel reports the bit.
#ifdef HWCAP2_CSSC
    constexpr unsigned long cssc=HWCAP2_CSSC;
#else
    constexpr unsigned long cssc=1UL<<34;
#endif
    return (getauxval(AT_HWCAP2)&cssc)!=0;
#elif defined(__APPLE__) && defined(__aarch64__)
    if (cpu!=NEW_LANG_BUNDLE_ARM_CSSC) return false;
    int supported=0;
    size_t size=sizeof(supported);
    return sysctlbyname("hw.optional.arm.FEAT_CSSC",&supported,&size,nullptr,0)==0
        && size==sizeof(supported) && supported==1;
#else
    return false;
#endif
}
}
