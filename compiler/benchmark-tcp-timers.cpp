// Compile with the measured runtime directory on the include path. Include
// its implementation to time Socket::arm without exposing it in the API.
#include "tcp.cpp"
#include <cstdio>
#include <vector>

int main() {
    using namespace lang::tcp;
    for (unsigned count : {16,128,4096,65536}) {
        Socket server(-1,true);
        server.timeout=std::chrono::milliseconds(5000);
        server.reactor=std::make_unique<Reactor>();
        std::vector<Socket> clients;
        clients.reserve(count);
        for (unsigned i=0;i<count;++i) {
            clients.emplace_back(-1,false);
            clients.back().arm(server,i+1);
        }
        // An odd stride visits each peer once per cycle for powers of two.
        constexpr unsigned iterations=1<<20;
        auto start=Clock::now();
        for (unsigned i=0;i<iterations;++i) {
            unsigned idx=(i*101)&(count-1);
            clients[idx].arm(server,idx+1);
        }
        double ns=std::chrono::duration<double,std::nano>(Clock::now()-start).count();
        if (server.reactor->timers.size()!=count) return 1;
        std::printf("%u,%.2f\n",count,ns/iterations);
    }
}
