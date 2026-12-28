// Link against one build of liblang_blob_runtime.a at a time.
#include "lang/blob_runtime.h"
#include <chrono>
#include <cstdio>
#include <string>

int main() {
    auto* ctx=syntrel_blob_context_create(8192,16384);
    std::string source(4096,'x');
    auto* input=syntrel_blob_from_bytes(ctx,reinterpret_cast<const uint8_t*>(source.data()),source.size(),0);
    if (!input) return 1;
    for (int decode:{0,1}) for (int length:{1,3,7,10,16,24,128,1024,4096}) {
        int n=length>128?300000:1500000;
        int offset=length==4096?0:5;
        auto start=std::chrono::steady_clock::now();
        for (int i=0;i<n;++i) {
            auto* result=syntrel_blob_slice(ctx,input,3,offset,offset+length,0,0);
            if (!result || (decode && !syntrel_blob_is_utf8(result)) || syntrel_blob_release_one(ctx,result)) return 1;
        }
        auto elapsed=std::chrono::steady_clock::now()-start;
        std::printf("%d-%d %.3f\n",decode,length,std::chrono::duration<double,std::nano>(elapsed).count()/n);
    }
    syntrel_blob_context_destroy(ctx);
}
