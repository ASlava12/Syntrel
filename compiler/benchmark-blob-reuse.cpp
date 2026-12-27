// Link against one build's liblang_blob_runtime.a without LTO. This single-threaded
// probe counts ordinary scalar operator new calls, including string allocations.
#include "lang/blob_runtime.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <new>

static size_t allocations;
static bool reject;
void* operator new(size_t size) {
    ++allocations;
    if (reject) throw std::bad_alloc();
    if (void* p=std::malloc(size?size:1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p,size_t) noexcept { std::free(p); }

int main() {
    constexpr size_t rounds=10000;
    std::array<uint8_t,256> data{};
    std::puts("bytes,concurrent,rounds,allocations,peak_payload");
    for (size_t bytes:{0,8,256}) for (size_t count:{1,8,16,24}) {
        auto* ctx=syntrel_blob_context_create(data.size(),data.size()*24);
        if (!ctx) return 1;
        std::array<syntrel_blob*,24> batch{};
        allocations=0;
        for (size_t r=0;r<rounds;++r) {
            for (size_t i=0;i<count;++i) {
                batch[i]=syntrel_blob_from_bytes(ctx,data.data(),bytes,0);
                if (!batch[i] || syntrel_blob_byte_length(batch[i])!=bytes) return 1;
            }
            if (syntrel_blob_transfer(ctx,nullptr,0,batch.data(),count)!=SYNTREL_OK ||
                syntrel_blob_live(ctx)!=0) return 1;
        }
        auto peak=syntrel_blob_peak(ctx);
        if (peak!=count*(bytes?bytes:1)) return 1;
        std::printf("%zu,%zu,%zu,%zu,%zu\n",bytes,count,rounds,allocations,static_cast<size_t>(peak));
        syntrel_blob_context_destroy(ctx);
    }
    // Fail during construction after taking a recycled node. The previous
    // payload must stay valid and a subsequent allocation must still work.
    auto* ctx=syntrel_blob_context_create(data.size(),2*data.size());
    if (!ctx) return 1;
    auto* live=syntrel_blob_from_scalar(ctx,'a');
    auto* seed=syntrel_blob_from_scalar(ctx,'b');
    if (!live || !seed || syntrel_blob_release_one(ctx,seed)!=SYNTREL_OK) return 1;
    reject=true;
    auto* failed=syntrel_blob_from_bytes(ctx,data.data(),data.size(),0);
    reject=false;
    if (failed || syntrel_blob_status(ctx)!=SYNTREL_BLOB_MEMORY ||
        syntrel_blob_live(ctx)!=1 || syntrel_blob_peak(ctx)!=2 ||
        syntrel_blob_index(live,0,0)!='a') return 1;
    auto* retry=syntrel_blob_from_bytes(ctx,data.data(),data.size(),0);
    if (!retry || syntrel_blob_release_pair(ctx,retry,live)!=SYNTREL_OK ||
        syntrel_blob_live(ctx)!=0) return 1;
    syntrel_blob_context_destroy(ctx);
}
