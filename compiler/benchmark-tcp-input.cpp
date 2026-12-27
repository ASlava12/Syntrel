// Link against the files and blob runtime archives from the build being measured.
#include "lang/tcp.hpp"
#include <cstdio>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

int main() {
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id) { return lang::tcp::exchange(ctx,{},op,id); };
    auto server=call(6,5000ULL<<16).value;
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    addr.sin_port=htons(call(1,server).value);
    int fd=::socket(AF_INET,SOCK_STREAM,0);
    if (fd<0 || ::connect(fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))) return 1;
    constexpr size_t count=1024, size=64;
    std::vector<std::string> keep;
    keep.reserve(count);
    size_t capacity=0;
    for (size_t i=0;i<count;++i) {
        const std::string input(size,static_cast<char>(i));
        if (::write(fd,input.data(),size)!=size) return 1;
        auto event=call(7,server);
        // Reject fragmented samples so each run retains exactly count strings.
        if (event.status!=10 || event.bytes!=input) return 1;
        keep.push_back(std::move(event.bytes));
        capacity+=keep.back().capacity();
    }
    for (size_t i=0;i<count;++i)
        if (keep[i]!=std::string(size,static_cast<char>(i))) return 1;
    rusage usage{};
    if (::getrusage(RUSAGE_SELF,&usage)) return 1;
#ifdef __APPLE__
    const auto peak=usage.ru_maxrss/1024;
#else
    const auto peak=usage.ru_maxrss;
#endif
    std::printf("messages=%zu bytes=%zu capacity=%zu peak_kib=%ld\n",count,count*size,capacity,peak);
    ::close(fd);
}
