// Single-threaded probe of ordinary scalar operator new calls in warmed-up
// native TCP sends or reads (--receive or --mixed). Link the files and blob runtime archives without LTO.
#include "lang/file_runtime.h"
#include <cstdio>
#include <cstdlib>
#include <new>
#include <cstring>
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

int main(int argc,char** argv) {
    const bool mixed=argc==2 && !std::strcmp(argv[1],"--mixed");
    if (argc>2 || (argc==2 && !mixed && std::strcmp(argv[1],"--receive"))) return 1;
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
    constexpr unsigned rounds=10000;
    if (argc==2) {
        std::puts("bytes,rounds,allocations");
        unsigned char input[1024]{};
        for (size_t fixed=64;fixed<=sizeof input;fixed*=2) {
            const unsigned warmup=mixed?4:1;
            for (unsigned i=0;i<rounds+warmup;++i) {
                if (i==warmup) allocations=0;
                const size_t size=mixed?(128u<<(i%4)):fixed;
                input[size-1]=static_cast<unsigned char>(i);
                if (::write(fd,input,size)!=static_cast<ssize_t>(size)) return 1;
                uint64_t status=0,id=0;
                auto* data=syntrel_tcp_exchange(ctx,empty,7,server,&status,&id);
                // Reject fragmented samples so all runs have equal event counts.
                if (!data || status!=10 || id!=peer || syntrel_blob_byte_length(data)!=size ||
                    std::memcmp(syntrel_blob_data(data),input,size) ||
                    syntrel_blob_release_one(ctx,data)!=SYNTREL_OK || syntrel_blob_live(ctx)!=3) return 1;
            }
            if (mixed) {
                std::printf("128/256/512/1024,%u,%zu\n",rounds,allocations);
                break;
            }
            std::printf("%zu,%u,%zu\n",fixed,rounds,allocations);
        }
        call(5,server,0);
        ::close(fd);
        syntrel_blob_context_destroy(ctx);
        return 0;
    }
    std::puts("buffers,rounds,enqueue_allocations,total_allocations");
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
