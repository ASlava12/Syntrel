#pragma once
#include <algorithm>
#include <cstdint>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#ifdef __OpenBSD__
#include <signal.h>
#include <pthread_np.h>
#endif
#endif
#if defined(__linux__) && !defined(__GLIBC__)
#include <cstdio>
#include <cstring>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace lang::detail {
#if defined(__linux__) && !defined(__GLIBC__)
// musl may report just the mapped pages of the expandable main stack.
// Only extend that estimate for the kernel's stack mapping, and never
// past another mapping. Retain the pthread estimate without procfs.
inline void main_stack_bounds(std::uintptr_t& bottom,std::size_t& size) noexcept {
    rlimit limit{};
    if (syscall(SYS_gettid)!=getpid() || getrlimit(RLIMIT_STACK,&limit) ||
        limit.rlim_cur==RLIM_INFINITY || !limit.rlim_cur) return;
    auto* maps=std::fopen("/proc/self/maps","re");
    if (!maps) return;
    char row[512];
    unsigned long low,high,previous=0;
    const auto here=reinterpret_cast<std::uintptr_t>(&maps);
    while (std::fgets(row,sizeof row,maps)) {
        char name[16]{};
        const int fields=std::sscanf(row,"%lx-%lx %*s %*s %*s %*s %15s",&low,&high,name);
        if (fields<2 || low<previous || low>=high) break;
        if (here<high) {
            if (here>=low && fields==3 && std::strcmp(name,"[stack]")==0 &&
                high>limit.rlim_cur && high-limit.rlim_cur>=previous) {
                bottom=high-limit.rlim_cur;
                size=limit.rlim_cur;
            }
            break;
        }
        previous=high;
        if (!std::strchr(row,'\n')) {
            int ch;
            do { ch=std::fgetc(maps); } while (ch!='\n' && ch!=EOF);
        }
    }
    std::fclose(maps);
}
#endif
// The supported application targets have downward-growing stacks.
// Query the executing thread, including workers with smaller stacks.
inline std::uint64_t stack_floor(std::uint64_t frame) noexcept {
#ifndef _WIN32
    auto self=pthread_self();
#endif
    std::uintptr_t bottom=0;
    std::size_t size=0;
#ifdef _WIN32
    // StackLimit moves when the guard page grows. Query the reservation
    // containing this thread's local variable, including uncommitted pages.
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(&region,&region,sizeof region) || !region.AllocationBase) return UINT64_MAX;
    bottom=reinterpret_cast<std::uintptr_t>(region.AllocationBase);
    const auto here=reinterpret_cast<std::uintptr_t>(&region);
    if (here<=bottom) return UINT64_MAX;
    size=here-bottom;
#elif defined(__OpenBSD__) || defined(__APPLE__)
#ifdef __OpenBSD__
    // On a downward-growing stack OpenBSD reports the upper bound.
    stack_t segment{};
    if (pthread_stackseg_np(self,&segment)) return UINT64_MAX;
    const auto top=reinterpret_cast<std::uintptr_t>(segment.ss_sp);
    size=segment.ss_size;
    const auto here=reinterpret_cast<std::uintptr_t>(&segment);
    if (here>=top || top-here>=size) return UINT64_MAX;
#else
    const auto top=reinterpret_cast<std::uintptr_t>(pthread_get_stackaddr_np(self));
    size=pthread_get_stacksize_np(self);
#endif
    if (pthread_main_np()) {
        rlimit limit{};
        if (getrlimit(RLIMIT_STACK,&limit)==0)
            size=std::min<std::uint64_t>(size,limit.rlim_cur);
    }
    if (!top || top<size) return UINT64_MAX;
    bottom=top-size;
#elif defined(__linux__)
#ifndef __GLIBC__
    // Query the main mapping first. musl's fallback probes one page at
    // a time, which can scan the entire reserved address space under QEMU.
    main_stack_bounds(bottom,size);
#endif
    if (!size) {
        pthread_attr_t attr;
        if (pthread_getattr_np(self,&attr)) return UINT64_MAX;
        void* base=nullptr;
        auto error=pthread_attr_getstack(&attr,&base,&size);
        pthread_attr_destroy(&attr);
        if (error || !base) return UINT64_MAX;
        bottom=reinterpret_cast<std::uintptr_t>(base);
    }
#else
    return UINT64_MAX;
#endif
    // Keep headroom for the runtime, ABI alignment, red zone and error
    // propagation even after the largest generated frame has been entered.
    constexpr std::uint64_t runtime_space=64*1024;
    if (size<=runtime_space || frame>=size-runtime_space || bottom>UINT64_MAX-size)
        return UINT64_MAX;
    return bottom+runtime_space+frame;
}
}
