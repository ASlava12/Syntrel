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
    for (uint8_t dividend:{98,101}) for (auto op:{SYNTREL_BIG_DIV_PAIR,SYNTREL_BIG_MOD_PAIR}) {
        std::unique_ptr<syntrel_big_context,decltype(&syntrel_big_context_destroy)>
            owner(syntrel_big_context_create(128,32),syntrel_big_context_destroy);
        auto* ctx=owner.get();
        if (!ctx) return 1;
        uint8_t y=7;
        auto* a=syntrel_big_from_bits(ctx,8,0,&dividend);
        auto* b=syntrel_big_from_bits(ctx,8,0,&y);
        if (!a || !b) return 1;
        std::size_t start=0;
        for (int i=0;i<=100000;++i) {
            auto* first=syntrel_big_binary(ctx,op,a,b);
            if (!first || syntrel_big_live(ctx)!=24) return 2;
            auto* second=syntrel_big_division_finish(ctx);
            if (!second || syntrel_big_live(ctx)!=32) return 3;
            bool qr=op==SYNTREL_BIG_DIV_PAIR;
            if (syntrel_big_count(qr?first:second)!=14 || syntrel_big_count(qr?second:first)!=dividend%y) return 4;
            syntrel_big* released[]={i%2?first:second,i%2?second:first};
            if (syntrel_big_transfer(ctx,nullptr,0,released,2)!=SYNTREL_OK) return 5;
            if (!i) start=calls;
        }
        auto count=calls-start;
        std::printf("%d / 7 %s new=%zu peak=%llu\n",dividend,op==SYNTREL_BIG_DIV_PAIR?"qr":"rq",count,
                    static_cast<unsigned long long>(syntrel_big_peak(ctx)));
    }
}
