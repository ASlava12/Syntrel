// Standalone probe for the native Int runtime. Count scalar operator new
// calls only inside the steady-state loop, with no formatting or I/O.
#include "lang/bigint_runtime.h"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <new>

static std::size_t calls;
void* operator new(std::size_t n) {
    ++calls;
    if (void* p=std::malloc(n?n:1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p,std::size_t) noexcept { std::free(p); }

int main() {
    for (unsigned width:{1,8,32,64,65,128}) {
        std::unique_ptr<syntrel_big_context,decltype(&syntrel_big_context_destroy)>
            owner(syntrel_big_context_create(129,24),syntrel_big_context_destroy);
        auto* ctx=owner.get();
        if (!ctx) return 1;
        uint8_t input[16]{};
        if (width>1) input[(width-1)/8]=static_cast<uint8_t>(1u<<((width-1)%8));
        std::size_t start=0;
        for (int i=0;i<=100000;++i) {
            auto* n=syntrel_big_from_bits(ctx,width,0,input);
            if (!n || syntrel_big_transfer(ctx,nullptr,0,&n,1)!=SYNTREL_OK) return 1;
            if (!i) start=calls;
        }
        auto count=calls-start;
        if (syntrel_big_live(ctx)!=0 || syntrel_big_peak(ctx)!=(width/64+1)*8) return 2;
        std::printf("width=%u new=%zu\n",width,count);
    }
}
