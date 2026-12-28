// Single-threaded probe of ordinary scalar operator new calls in warmed-up
// native TCP sends. Link the files and blob runtime archives without LTO.
#include "lang/file_runtime.h"
#include <cstdio>
#include <cstdlib>
#include <new>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static size_t allocations;
void* operator new(size_t size) {
    ++allocations;
    if (void* p=std::malloc(size?size:1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p,size_t) noexcept { std::free(p); }

int main() {
    auto* ctx=syntrel_blob_context_create(1024,4096);
    if (!ctx) return 1;
    auto* empty=syntrel_blob_from_bytes(ctx,nullptr,0,0);
    uint8_t bytes[]={'a','b'};
    auto* a=syntrel_blob_from_bytes(ctx,bytes,1,0);
    auto* b=syntrel_blob_from_bytes(ctx,bytes+1,1,0);
    if (!a || !b || !empty) return 1;
    auto call=[&](uint64_t op,uint64_t id,uint64_t expected,syntrel_blob* first=nullptr,syntrel_blob* second=nullptr) {
        uint64_t status=0,value=0;
        auto* result=syntrel_tcp_pair(ctx,first?first:empty,second,op,id,&status,&value);
        if (!result || status!=expected || syntrel_blob_release_one(ctx,result)!=SYNTREL_OK) std::exit(1);
        return value;
    };
    auto server=call(6,5000ULL<<16,0);
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    addr.sin_port=htons(call(1,server,0));
    int fd=::socket(AF_INET,SOCK_STREAM,0);
    if (fd<0 || ::connect(fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr)) ||
        ::write(fd,"x",1)!=1) return 1;
    auto peer=call(7,server,10);
    std::puts("buffers,rounds,enqueue_allocations,total_allocations");
    constexpr unsigned rounds=10000;
    for (unsigned parts=1;parts<=2;++parts) {
        size_t enqueue=0;
        for (unsigned i=0;i<=rounds;++i) {
            if (i==1) allocations=enqueue=0;
            auto before=allocations;
            call(8,peer,0,a,parts==2?b:nullptr);
            enqueue+=allocations-before;
            if (call(7,server,11)!=peer || syntrel_blob_live(ctx)!=3) return 1;
            char data[2];
            if (::recv(fd,data,parts,MSG_WAITALL)!=parts || data[0]!='a' || (parts==2 && data[1]!='b')) return 1;
        }
        std::printf("%u,%u,%zu,%zu\n",parts,rounds,enqueue,allocations);
    }
    call(5,server,0);
    ::close(fd);
    syntrel_blob_context_destroy(ctx);
}
