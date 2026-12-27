// Link against liblang_list_runtime.a without LTO. Both paths use the same
// runtime and live lists. The generic path gets prebuilt reference arrays.
#include "lang/list_runtime.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>

int main() {
    constexpr unsigned rounds=10, iterations=500000;
    const syntrel_list_descriptor d{4,36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    auto* c=syntrel_list_context_create(8,1024,1024,nullptr,nullptr);
    if (!c) return 1;
    auto create=[&]{return syntrel_list_create(c,&d,nullptr,0,1);};
    auto *a=create(),*b=create(),*z=create();
    if (!a || !b || !z || syntrel_list_retain_one(c,a)) return 1;
    const syntrel_payload_ref refs[]{{a,SYNTREL_PAYLOAD_LIST},{b,SYNTREL_PAYLOAD_LIST},{z,SYNTREL_PAYLOAD_LIST}};
    const auto initial=syntrel_list_live(c);
    // Exchange one extra owner back and forth. The three original owners
    // survive every iteration, so neither path measures allocation.
    auto sample=[&]<bool Triple,bool Direct>() {
        const auto start=std::chrono::steady_clock::now();
        for (unsigned i=0;i<iterations;++i) {
            if constexpr (Triple && Direct) {
                if (syntrel_list_retain_triple(c,a,b,z) || syntrel_list_release_triple(c,a,b,z)) std::abort();
            } else if constexpr (Triple) {
                if (syntrel_list_transfer(c,refs,3,nullptr,0) || syntrel_list_transfer(c,nullptr,0,refs,3)) std::abort();
            } else if constexpr (Direct) {
                if (syntrel_list_exchange(c,nullptr,nullptr,b,nullptr,nullptr,a) ||
                    syntrel_list_exchange(c,nullptr,nullptr,a,nullptr,nullptr,b)) std::abort();
            } else {
                if (syntrel_list_transfer(c,refs+1,1,refs,1) || syntrel_list_transfer(c,refs,1,refs+1,1)) std::abort();
            }
        }
        auto elapsed=std::chrono::steady_clock::now()-start;
        if (syntrel_list_live(c)!=initial) std::abort();
        return std::chrono::duration<double,std::nano>(elapsed).count()/(2*iterations);
    };
    std::puts("round,operation,path,ns_per_call");
    auto run=[&]<bool Triple,bool Direct>(unsigned i) {
        double ns=sample.operator()<Triple,Direct>();
        std::printf("%u,%s,%s,%.3f\n",i,Triple?"triple":"exchange",Direct?"direct":"generic",ns);
    };
    for (unsigned i=0;i<rounds;++i) {
        if (i%2) {
            run.operator()<true,true>(i);
            run.operator()<true,false>(i);
            run.operator()<false,true>(i);
            run.operator()<false,false>(i);
        } else {
            run.operator()<false,false>(i);
            run.operator()<false,true>(i);
            run.operator()<true,false>(i);
            run.operator()<true,true>(i);
        }
    }
    if (syntrel_list_release_one(c,a) || syntrel_list_release_triple(c,a,b,z) || syntrel_list_live(c)) return 1;
    syntrel_list_context_destroy(c);
}
