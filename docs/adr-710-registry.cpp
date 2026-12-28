// Measure exchange calls with a rotating peer, repeated peer and listener.
// All connections are established outside the timed section.
#include "lang/tcp.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <netinet/in.h>
#include <unistd.h>
#include <vector>

int main() {
    lang::tcp::Context context;
    auto call=[&](uint64_t op,uint64_t id,uint64_t expected=0) {
        auto result=lang::tcp::exchange(context,{},op,id);
        if (result.status!=expected) std::abort();
        return result.value;
    };
    auto server=call(6,0);
    sockaddr_in address{};
    address.sin_family=AF_INET;
    address.sin_port=htons(call(1,server));
    address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    std::vector<int> sockets;
    std::vector<uint64_t> peers;
    for (unsigned count : {1,16,128,512}) {
        while (peers.size()<count) {
            int fd=socket(AF_INET,SOCK_STREAM,0);
            if (fd<0 || connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address))
                || write(fd,"a",1)!=1) std::abort();
            sockets.push_back(fd);
            peers.push_back(call((2000ULL<<8)|13,server,10));
        }
        for (unsigned repeats : {1,2}) {
            auto measure=[&](unsigned iterations) {
                using Clock=std::chrono::steady_clock;
                auto start=Clock::now();
                uint64_t active=0;
                for (unsigned i=0;i<iterations;++i) {
                    auto peer=peers[i&(count-1)];
                    call(22,peer);
                    if (repeats==2) call(22,peer);
                    active+=call(17,server);
                }
                auto elapsed=std::chrono::duration<double,std::nano>(Clock::now()-start);
                if (active!=uint64_t(count)*iterations) std::abort();
                return elapsed.count()/iterations;
            };
            measure(20000);
            std::printf("%u,%u,%.3f\n",count,repeats,measure(1000000));
        }
    }
    call(5,server);
    for (int fd:sockets) close(fd);
}
