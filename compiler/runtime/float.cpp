#include "lang/float_runtime.h"

namespace {
void save(uint64_t& control,uint64_t& status) {
#if (defined(__linux__) || defined(__APPLE__) || defined(__OpenBSD__)) && defined(__x86_64__)
    uint32_t mxcsr=0;
    __asm__ volatile("stmxcsr %0":"=m"(mxcsr)::"memory");
    control=mxcsr;
    status=0;
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__aarch64__)
    __asm__ volatile("mrs %0, fpcr\n\tmrs %1, fpsr":"=r"(control),"=r"(status)::"memory");
#else
    control=0;
    status=0;
#endif
}
void restore([[maybe_unused]] uint64_t control,[[maybe_unused]] uint64_t status) {
#if (defined(__linux__) || defined(__APPLE__) || defined(__OpenBSD__)) && defined(__x86_64__)
    uint32_t mxcsr=static_cast<uint32_t>(control);
    __asm__ volatile("ldmxcsr %0"::"m"(mxcsr):"memory");
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__aarch64__)
    __asm__ volatile("msr fpcr, %0\n\tmsr fpsr, %1"::"r"(control),"r"(status):"memory");
#endif
}

struct CallbackEnvironment {
    syntrel_float_scope& scope;
    uint64_t control{},status{};
    explicit CallbackEnvironment(syntrel_float_scope& value):scope(value) {
        save(control,status);
        restore(scope.control,scope.status);
    }
    ~CallbackEnvironment() {
        save(scope.control,scope.status);
        restore(control,status);
    }
};
int32_t relay_write(void* data,uint32_t stream,const uint8_t* bytes,uint64_t size,uint64_t* written) {
    auto& scope=*static_cast<syntrel_float_scope*>(data);
    const CallbackEnvironment caller(scope);
    return scope.caller_sink->write(scope.caller_sink->user,stream,bytes,size,written);
}
}

const syntrel_console_sink* syntrel_float_enter(syntrel_float_scope* scope,const syntrel_console_sink* sink) {
    save(scope->control,scope->status);
#if (defined(__linux__) || defined(__APPLE__) || defined(__OpenBSD__)) && defined(__x86_64__)
    // Mask exceptions, select nearest-even, and enable gradual underflow.
    restore(0x1f80,0);
#else
    restore(0,0);
#endif
    if (!sink || !sink->write) return sink;
    scope->caller_sink=sink;
    scope->relay={scope,&relay_write};
    return &scope->relay;
}

void syntrel_float_leave(syntrel_float_scope* scope) {
    restore(scope->control,scope->status);
}
