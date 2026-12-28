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
    for (bool dynamic:{false,true}) {
        std::unique_ptr<syntrel_big_context,decltype(&syntrel_big_context_destroy)>
            owner(syntrel_big_context_create(128,24),syntrel_big_context_destroy);
        auto* ctx=owner.get();
        if (!ctx) return 1;
        uint8_t one=1;
        auto* n=syntrel_big_from_bits(ctx,1,0,&one);
        auto* step=syntrel_big_from_bits(ctx,1,0,&one);
        if (!n || !step) return 1;
        uint32_t limb=1;
        std::size_t start=0;
        for (int i=0;i<=100000;++i) {
            auto* next=dynamic?syntrel_big_binary(ctx,SYNTREL_BIG_ADD,n,step):
                               syntrel_big_add_constant(ctx,n,0,1,&limb);
            if (!next || syntrel_big_transfer(ctx,nullptr,0,&n,1)!=SYNTREL_OK) return 1;
            n=next;
            if (!i) start=calls;
        }
        auto count=calls-start;
        if (syntrel_big_count(n)!=100002 || syntrel_big_peak(ctx)!=24) return 2;
        std::printf("%s new=%zu\n",dynamic?"dynamic":"literal",count);
    }
}
