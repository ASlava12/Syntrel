// Compile with list.cpp and the list_wire.cpp revision being measured, without LTO.
#include "lang/list_runtime.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

int main() {
    constexpr unsigned count=1u<<20;
    auto* context=syntrel_list_context_create(count,1ull<<30,0,nullptr,nullptr);
    if (!context) return 1;
    std::puts("bits,round,repetitions,ns_per_scan");
    for (unsigned bits:{5,8,32,64}) {
        const syntrel_wire_type scalar{SYNTREL_WIRE_FIXED,bits,0,0,nullptr};
        const auto* child=&scalar;
        const auto stride=(bits+7)/8;
        const syntrel_wire_type list{SYNTREL_WIRE_LIST,0,0,32+stride,&child};
        std::vector<uint8_t> bytes(8+count*stride);
        for (unsigned i=0;i<8;++i) bytes[i]=static_cast<uint8_t>(uint64_t(count)>>(8*i));
        auto measure=[&](unsigned repetitions) {
            auto start=std::chrono::steady_clock::now();
            for (unsigned r=0;r<repetitions;++r) {
                uint64_t offset=0;
                if (syntrel_list_prescan(context,&list,bytes.data(),bytes.size(),&offset)!=SYNTREL_OK ||
                    offset!=bytes.size()) std::abort();
            }
            return std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-start).count();
        };
        // Amortize clock overhead when no payload traversal is required.
        unsigned repetitions=1;
        while (repetitions<1048576 && measure(repetitions)<1000000) repetitions*=2;
        for (unsigned i=1;i<=21;++i)
            std::printf("%u,%u,%u,%.3f\n",bits,i,repetitions,measure(repetitions)/repetitions);
    }
    syntrel_list_context_destroy(context);
}
