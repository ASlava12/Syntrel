#include "lang/tcp.hpp"
#include "lang/task_runtime.h"
#include "lang/files.hpp"
#include "lang/file_runtime.h"
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <netinet/in.h>
#include <set>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
namespace {
void require(bool ok,const char* message) {
    if (!ok) {
        std::fprintf(stderr,"%s\n",message);
        std::exit(1);
    }
}
int connect_local(uint64_t port) {
    int fd=::socket(AF_INET,SOCK_STREAM,0);
    sockaddr_in address{};
    address.sin_family=AF_INET;
    address.sin_port=htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    require(fd>=0 && ::connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0,"connect");
    return fd;
}
// Alter the opened regular file at the reservation boundary. A shorter
// prefix might be valid JSON, but must never become a successful snapshot.
void resized_file() {
    char path[]="/tmp/syntrel-size-XXXXXX";
    int fd=::mkstemp(path);
    require(fd>=0,"size fixture");
    struct Change { int fd; off_t after; };
    for (off_t after:{2,6}) {
        require(::ftruncate(fd,4)==0,"initial length");
        Change change{fd,after};
        uint64_t remaining=4;
        auto alter=[](void* state,uint64_t size) {
            auto* change=static_cast<Change*>(state);
            require(size==4 && ::ftruncate(change->fd,change->after)==0,"resize before read");
            return true;
        };
        auto result=lang::files::read(path,UINT64_MAX,UINT64_MAX,remaining,false,{&change,alter});
        require(result.status==(after==2?SYNTREL_FILE_IO_FAILURE:SYNTREL_FILE_TOO_LARGE) &&
                result.bytes.empty() && remaining==(after==2?2u:0u),"reject resized input");
    }
    ::close(fd);
    ::unlink(path);
}
void inherited_listener() {
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id) { return lang::tcp::exchange(ctx,{},op,id); };
    ::unsetenv("SYNTREL_LISTEN_FD");
    ::unsetenv("SYNTREL_LISTEN_GROUP_FD");
    require(call(26,0).status==2,"no implicit listener");
    int fd=::socket(AF_INET,SOCK_STREAM,0);
    sockaddr_in local{};
    local.sin_family=AF_INET;
    local.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    require(fd>=3 && !::bind(fd,reinterpret_cast<sockaddr*>(&local),sizeof(local)) &&
            !::listen(fd,8) && !fcntl(fd,F_SETFL,O_NONBLOCK),"create inherited listener");
    require(!::setenv("SYNTREL_LISTEN_FD",std::to_string(fd).c_str(),1),"pass listener");
    require(!fcntl(fd,F_SETFD,FD_CLOEXEC) && call(26,0).status==2,"private listener rejected");
    require(!fcntl(fd,F_SETFD,0),"make inheritable");
    auto server=call(26,2000);
    require(!server.status && (fcntl(fd,F_GETFD)&FD_CLOEXEC),"claim listener");
    require(call(26,0).status==2,"no double adoption");
    int other=::dup(fd);
    require(other>=0 && !::setenv("SYNTREL_LISTEN_FD",std::to_string(other).c_str(),1),"duplicate for sibling");
    auto sibling=call(26,2000);
    ::unsetenv("SYNTREL_LISTEN_FD");
    require(!sibling.status && !call(19,server.value).status,"retire one acceptor");
    require(fcntl(fd,F_GETFD)<0 && errno==EBADF,"close owned descriptor");
    int client=connect_local(call(1,sibling.value).value);
    require(::write(client,"x",1)==1,"write to sibling");
    auto event=call((2000ULL<<8)|13,sibling.value);
    require(event.status==10 && event.bytes=="x","second acceptor survives");
    require(!call(5,sibling.value).status && !call(5,server.value).status,"close both reactors");
    ::close(client);
}
void listener_group(uint64_t workers) {
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id) { return lang::tcp::exchange(ctx,{},op,id); };
    auto* file=std::tmpfile();
    require(file!=nullptr,"temporary group counters");
    int backing=fileno(file);
    uint64_t header[]={UINT64_C(0x53594e4752503031),workers,0};
    auto count=[&]() {
        uint64_t n=0;
        require(::pread(backing,&n,sizeof(n),2*sizeof(n))==sizeof(n),"read shared count");
        return n;
    };
    auto start=[&]() {
        int fd=::socket(AF_INET,SOCK_STREAM,0);
        sockaddr_in local{};
        local.sin_family=AF_INET;
        local.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        require(fd>=3 && !::bind(fd,reinterpret_cast<sockaddr*>(&local),sizeof(local)) &&
                !::listen(fd,8) && !fcntl(fd,F_SETFL,O_NONBLOCK),"create group listener");
        int group=::dup(backing);
        require(group>=3 && !::setenv("SYNTREL_LISTEN_FD",std::to_string(fd).c_str(),1) &&
                !::setenv("SYNTREL_LISTEN_GROUP_FD",std::to_string(group).c_str(),1),"pass group");
        auto result=call(26,0);
        ::unsetenv("SYNTREL_LISTEN_FD");
        ::unsetenv("SYNTREL_LISTEN_GROUP_FD");
        if (result.status) ::close(group);
        else require(fcntl(group,F_GETFD)<0 && errno==EBADF,"mapping releases group descriptor");
        return result;
    };
    require(start().status==2,"reject truncated group");
    require(::write(backing,header,sizeof(header))==sizeof(header),"initialize counters");
    auto server=start();
    require(!server.status,"open group listener");
    auto port=call(1,server.value).value;
    // Queue a burst before entering the reactor. No peer sends anything
    // initially, so a finite wait can return only on its own deadline.
    std::vector<int> queued;
    for (unsigned i=0;i<7;++i) queued.push_back(connect_local(port));
    require(!call((2ULL<<8)|18,server.value).status,"limit a shared listener");
    auto wait=[&](uint64_t ms) { return call((ms<<8)|13,server.value); };
    require(wait(0).status==14 && count()==1,"zero timeout consumes at most one listener event");
    require(wait(20).status==14 && count()==2,"stop admission at the limit");
    require(!call((5ULL<<8)|18,server.value).status,"raise shared limit");
    require(wait(20).status==14 && count()==5,"recheck admission limit inside burst");
    require(!call(18,server.value).status,"resume remaining accepts");
    require(wait(20).status==14 && count()==queued.size(),"drain burst without blocking on empty queue");
    for (int fd:queued) require(::write(fd,"b",1)==1,"write after accept burst");
    std::set<uint64_t> seen;
    for (unsigned i=0;i<queued.size();++i) {
        auto event=wait(1000);
        require(event.status==10 && event.bytes=="b" && seen.insert(event.value).second,
                "every peer registered exactly once");
    }
    // Make both the listener and an established peer ready. The reactor
    // must return to the ready queue before draining another full backlog.
    auto active=queued.size();
    require(::write(queued.front(),"r",1)==1,"old peer ready before another burst");
    for (unsigned i=0;i<6;++i) queued.push_back(connect_local(port));
    auto prior=wait(1000);
    require(prior.status==10 && prior.bytes=="r" && seen.count(prior.value) &&
            count()<=active+(workers>4?4:1),"bounded admission ahead of a ready peer");
    require(wait(30).status==14 && count()==queued.size(),"resume backlog after old peer");
    require(!call(5,server.value).status && !count(),"release burst shared count");
    for (int fd:queued) ::close(fd);
    server=start();
    require(!server.status,"restart group after burst");
    port=call(1,server.value).value;
    // Simulate an unavailable sibling. A busy worker must still make progress
    // and continue serving existing peers while the listener is deferred.
    std::vector<int> clients;
    for (unsigned i=0;i<24;++i) {
        auto client=connect_local(port);
        clients.push_back(client);
        require(::write(client,"x",1)==1,"queue group connection");
        auto data=call((1000ULL<<8)|13,server.value);
        require(data.status==10 && data.bytes=="x" && count()==i+1,"bounded admission delay");
    }
    ::close(clients.back());
    clients.pop_back();
    require(call((1000ULL<<8)|13,server.value).status==12 && count()==clients.size(),"release peer count");
    // Drop and readmit a peer while this is still the only accepting worker.
    // The total must include the replacement and no stale closed descriptor.
    int replacement=connect_local(port);
    require(::write(replacement,"y",1)==1,"queue replacement peer");
    auto next=call((1000ULL<<8)|13,server.value);
    require(next.status==10 && next.bytes=="y" && count()==clients.size()+1,"readmit after release");
    require(::write(clients.front(),"z",1)==1,"reuse first group peer");
    auto existing=call((1000ULL<<8)|13,server.value);
    require(existing.status==10 && existing.bytes=="z" && count()==clients.size()+1,"preserve existing peer");
    require(!call(5,server.value).status && !count(),"release remaining group count");
    ::close(replacement);
    for (int fd:clients) ::close(fd);
    std::fclose(file);
}
long long cancel_waiters() {
    using Clock=std::chrono::steady_clock;
    lang::tcp::Context server;
    const auto listener=lang::tcp::exchange(server,{},6,0).value;
    struct Probe {
        uint64_t port;
        Clock::time_point failed;
    } probe{lang::tcp::exchange(server,{},1,listener).value,{}};
    require(probe.port!=0,"task cancellation listener");
    auto work=[](void* context,uint32_t index)->uint32_t {
        auto& p=*static_cast<Probe*>(context);
        lang::tcp::Context sockets;
        auto client=lang::tcp::exchange(sockets,{},28,3000);
        auto call=[&](uint64_t op) {
            return lang::tcp::exchange(sockets,{},op,client.value);
        };
        require(!client.status,"task client");
        if (index>=2)
            require(!call((2000ULL<<24)|(p.port<<8)|29).status,"task connect");
        require(!call((2000ULL<<8)|31).status,"task rendezvous");
        // A successful departure must not trigger cancellation.
        if (index==0) return 0;
        if (index==1) {
            std::this_thread::sleep_for(5ms);
            p.failed=Clock::now();
            return 1;
        }
        require(call(7).status==2 && syntrel_task_cancelled(),"cancel every waiting client");
        require(!call(5).status,"close after cancellation");
        return 0;
    };
    require(!syntrel_tasks_run(work,&probe,4),"task group");
    auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-probe.failed);
    for (int i=0;i<2;++i)
        require(lang::tcp::exchange(server,{},(1000ULL<<8)|13,listener).status==12,"cancelled peer closed");
    return elapsed.count();
}

void outbound_local() {
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id,std::string_view data={}) {
        return lang::tcp::exchange(ctx,data,op,id);
    };
    for (auto op:{33,34}) {
        auto first=call(op,0);
        auto last=call(op,0);
        require(!first.status && !last.status && last.value>=first.value,"nondecreasing CPU time");
    }
    auto start=call(30,0);
    auto server=call(6,0).value;
    auto port=call(1,server).value;
    auto client=call(28,1000).value;
    auto dial=(1000ULL<<24)|(port<<8)|29;
    require(call(29,client).status==2 && call(7,client).status==4,"empty client");
    auto peer=call(dial,client);
    require(!peer.status && !call(8,peer.value,"ping").status,"outgoing connect and queue");
    require(call(22,peer.value).status==5 && call(32,peer.value).status==5,"cannot pause a write");
    require(call(7,client).status==11,"outgoing sent");
    require(!call(22,peer.value).status && !call(32,peer.value).status,"resume before readiness");
    auto request=call((1000ULL<<8)|13,server);
    require(request.status==10 && request.bytes=="ping","loopback request");
    require(!call(8,request.value,"pong").status && call(7,server).status==11,"loopback reply");
    constexpr auto brief=(10ULL<<8)|13;
    require(!call(22,peer.value).status && !call(22,peer.value).status,"repeat pause");
    require(call(brief,client).status==14,"paused client with readable data");
    require(!call(32,peer.value).status && !call(32,peer.value).status,"repeat resume");
    auto answer=call(7,client);
    require(answer.status==10 && answer.value==peer.value && answer.bytes=="pong","client event");
    require(call(13,client).status==14,"no duplicate read");
    require(!call(22,request.value).status && !call(8,peer.value,"x").status &&
            call(7,client).status==11 && call(brief,server).status==14,"paused server");
    require(!call(32,request.value).status && call((1000ULL<<8)|13,server).bytes=="x",
            "resume server without sending");
    require(!call(22,peer.value).status && !call(5,request.value).status &&
            call(brief,client).status==14,"paused EOF");
    require(!call(32,peer.value).status && call(7,client).status==12 &&
            call(32,peer.value).status==4,"resume delivers EOF and retires peer");
    auto expiring=call(28,50).value;
    auto idle=call(dial,expiring);
    require(!idle.status && !call(22,idle.value).status,"pause idle client");
    auto timeout=call((1000ULL<<8)|13,expiring);
    require(timeout.status==13 && timeout.value==idle.value && call(32,idle.value).status==4,
            "paused client keeps its deadline");
    auto fresh=call(dial,client);
    require(!fresh.status && !call(5,client).status && call(8,fresh.value,"stale").status==4,"client lifetime");
    require(!call(5,server).status,"server close");
    auto other=call(28,1000).value;
    require(call(dial,other).status==2 && call(7,other).status==4,"failed connect leaves no peer");
    auto end=call(30,0);
    require(!start.status && !end.status && end.value>=start.value,"monotonic timer");
}
void registry_lifetime() {
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id,std::string_view data={}) {
        return lang::tcp::exchange(ctx,data,op,id);
    };
    constexpr uint64_t wait=(2000ULL<<8)|13;
    auto connect_peer=[&](uint64_t server) {
        int fd=connect_local(call(1,server).value);
        require(::write(fd,"a",1)==1,"write registry probe");
        auto event=call(wait,server);
        require(event.status==10 && event.bytes=="a","read registry probe");
        return std::pair{fd,event.value};
    };
    auto first=call(6,0).value;
    auto [a,x]=connect_peer(first);
    auto second=call(6,0).value;
    auto [b,y]=connect_peer(second);
    require(!call(8,y,"B").status && !call(8,x,"A").status,"interleaved queues");
    require(!call(5,first).status && call(8,x,"stale").status==4 &&
            call(1,first).status==4,"forget listener and queued peer together");
    ::close(a);
    auto sent=call(wait,second);
    char byte{};
    require(sent.status==11 && sent.value==y && ::read(b,&byte,1)==1 && byte=='B',
            "other listener retains its own queued response");
    require(!call(5,y).status && call(5,y).status==4,"explicit peer removal invalidates id");
    ::close(b);
    auto [fresh,z]=connect_peer(second);
    require(z!=x && z!=y && call(8,x,"old").status==4 && call(8,y,"old").status==4,
            "old ids cannot address replacement socket");
    require(!call(8,z,"Z").status && call(wait,second).status==11 &&
            ::read(fresh,&byte,1)==1 && byte=='Z',"replacement receives only its own response");
    require(!call(5,second).status,"close remaining listener");
    ::close(fresh);
}
void stop_accepting() {
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id) { return lang::tcp::exchange(ctx,{},op,id); };
    auto server=call(6,0).value;
    auto port=call(1,server).value;
    require(port && call(6,port).status==3,"exclusive listener");
    int a=connect_local(port);
    require(::write(a,"a",1)==1,"old client");
    auto peer=call((2000ULL<<8)|13,server);
    require(peer.status==10 && peer.bytes=="a","first event");
    require(call(35,peer.value).status==1,"drain requires a finite timeout");
    require(!call(19,server).status,"stop accepting");
    auto fresh=call(6,port);
    require(!fresh.status,"reuse port while draining");
    require(!call(19,server).status,"stop twice");
    int b=connect_local(port);
    require(::write(b,"b",1)==1 && ::write(a,"x",1)==1,"parallel clients");
    auto old=call((2000ULL<<8)|13,server);
    require(old.status==10 && old.value==peer.value && old.bytes=="x","serve old peer");
    require(!call(5,server).status,"retire old server");
    auto next=call((2000ULL<<8)|13,fresh.value);
    require(next.status==10 && next.bytes=="b","replacement unaffected");
    ::close(a);
    ::close(b);
}
void connection_limit() {
    lang::tcp::Context ctx;
    auto server=lang::tcp::exchange(ctx,{},6,0).value;
    auto call=[&](uint64_t op) { return lang::tcp::exchange(ctx,{},op,server); };
    auto limit=[&](uint64_t n) { require(call((n<<8)|18).status==0,"change limit"); };
    auto active=[&](uint64_t n) {
        auto count=call(17);
        require(count.status==0 && count.value==n,"active count");
    };
    auto port=call(1).value;
    auto client=[&](char c) {
        int fd=connect_local(port);
        require(::write(fd,&c,1)==1,"queue data");
        return fd;
    };
    auto next=[&](const char* data) {
        auto reply=call((2000ULL<<8)|13);
        require(reply.status==10 && reply.bytes==data,"accepted in order");
        return reply.value;
    };
    limit(1);
    int a=client('a');
    auto first=next("a");
    int b=client('b');
    require(call((20ULL<<8)|13).status==14,"queued while full");
    active(1);
    require(::write(a,"x",1)==1 && next("x")==first,"continue serving at capacity");
    limit(2);
    auto second=next("b");
    active(2);
    limit(1);
    int c=client('c');
    require(call((20ULL<<8)|13).status==14,"lowering preserves peers");
    active(2);
    require(lang::tcp::exchange(ctx,{},5,first).status==0,"retire first");
    require(call((20ULL<<8)|13).status==14,"still full");
    active(1);
    require(lang::tcp::exchange(ctx,"done",9,second).status==0,"finish second");
    auto closed=call((2000ULL<<8)|13);
    require(closed.status==12 && closed.value==second,"finish releases capacity");
    active(0);
    next("c");
    active(1);
    int d=client('d');
    require(call((20ULL<<8)|13).status==14,"full again");
    limit(0);
    next("d");
    active(2);
    require(call(5).status==0,"close limited server");
    for (int fd:{a,b,c,d}) ::close(fd);
}
void receive_ownership() {
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id) { return lang::tcp::exchange(ctx,{},op,id); };
    auto server=call(6,5000ULL<<16).value;
    auto port=call(1,server).value;
    int first=connect_local(port);
    const std::string prefix(64,'a');
    require(::write(first,prefix.data(),prefix.size())==64,"short input");
    auto saved=call(7,server);
    require(saved.status==10 && !saved.bytes.empty() && saved.bytes==prefix.substr(0,saved.bytes.size()),
            "short event");
    auto short_size=saved.bytes.size();
    require(saved.bytes.capacity()<16384,"small input does not retain the receive buffer");
    require(!call(5,saved.value).status,"retire first input");
    ::close(first);

    int second=connect_local(port);
    std::string body(32769,'b');
    for (size_t i=0;i<body.size();i+=73) body[i]='\0';
    std::thread writer([&]{
        size_t pos=0;
        while (pos<body.size()) {
            auto n=::write(second,body.data()+pos,body.size()-pos);
            if (n<0 && errno==EINTR) continue;
            require(n>0,"write binary input");
            pos+=static_cast<size_t>(n);
        }
        require(::shutdown(second,SHUT_WR)==0,"end binary input");
    });
    std::vector<std::string> chunks;
    for (;;) {
        auto event=call(7,server);
        if (event.status==12) break;
        require(event.status==10 && !event.bytes.empty() && event.bytes.size()<=16384,"binary event");
        chunks.push_back(std::move(event.bytes));
    }
    writer.join();
    std::string combined;
    for (auto& chunk:chunks) combined+=chunk;
    require(combined==body && saved.bytes==prefix.substr(0,short_size),"independent retained inputs");
    ::close(second);
}
// No later arrival or FIN can rescue a lost readiness notification here.
void read_recheck() {
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id,std::string_view bytes={}) {
        return lang::tcp::exchange(ctx,bytes,op,id);
    };
    auto server=call(6,3000ULL<<16).value;
    int fd=connect_local(call(1,server).value);
    auto wait=[&] { return call(13+(1000ULL<<8),server); };
    require(::write(fd,"x",1)==1,"initial read");
    auto first=wait();
    require(first.status==10 && first.bytes=="x","get peer");
    auto peer=first.value;
    require(!call(8,peer,"a").status && wait().status==11,"first send");
    // Sent gives queued readiness priority over the next first write.
    require(::write(fd,"y",1)==1 && !call(8,peer,"b").status,"readable before chained send");
    require(wait().status==11,"chained send");
    auto next=wait();
    require(next.status==10 && next.value==peer && next.bytes=="y","read after chained send");
    const std::string body(16384+37,'z');
    require(::write(fd,body.data(),body.size())==static_cast<ssize_t>(body.size()),"long input");
    std::string actual;
    while (actual.size()<body.size()) {
        auto event=wait();
        require(event.status==10 && event.value==peer && !event.bytes.empty(),"drain without FIN");
        actual+=event.bytes;
    }
    require(actual==body && call(13,server).status==14,"drain exactly once");
    require(::write(fd,"q",1)==1 && !::shutdown(fd,SHUT_WR),"last input and FIN");
    auto last=wait();
    require(last.status==10 && last.bytes=="q" && wait().status==12,"last bytes before EOF");
    ::close(fd);
}
void first_write() {
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id,std::string_view bytes={}) {
        return lang::tcp::exchange(ctx,bytes,op,id);
    };
    auto server=call(6,2000ULL<<16).value;
    auto port=call(1,server).value;
    int clients[2];
    uint64_t peers[2];
    for (int i=0;i<2;++i) {
        clients[i]=connect_local(port);
        require(::write(clients[i],"x",1)==1,"start first write test");
        auto data=call(7,server);
        require(data.status==10 && data.bytes=="x","connected peer");
        peers[i]=data.value;
    }
    require(call(8,peers[0],"a").status==0 && call(8,peers[0],"b").status==5,"busy before wait");
    char byte;
    require(::recv(clients[0],&byte,1,MSG_DONTWAIT)<0 && (errno==EAGAIN || errno==EWOULDBLOCK),
            "enqueue alone does not write");
    require(::write(clients[0],"y",1)==1,"pipeline while sending");
    auto sent=call(13,server);
    require(sent.status==11 && sent.value==peers[0],"zero-time poll completes first write");
    require(::read(clients[0],&byte,1)==1 && byte=='a',"first write exactly once");
    auto data=call(7,server);
    require(data.status==10 && data.value==peers[0] && data.bytes=="y","readable data survives send");
    require(!call(27,peers[0],"b").status && call(14,server).value==1,"queue without Sent");
    require(call(13,server).status==14 && !call(14,server).value,"poll flushes without Sent");
    require(::read(clients[0],&byte,1)==1 && byte=='b',"quiet write delivered");
    require(::write(clients[0],"z",1)==1,"next request after quiet write");
    data=call(7,server);
    require(data.status==10 && data.value==peers[0] && data.bytes=="z","resume input without Sent");
    // A chain of submissions from Sent must not starve a queued writable peer.
    require(!call(8,peers[0],"1").status && !call(8,peers[1],"2").status,"two queued responses");
    sent=call(7,server);
    require(sent.status==11 && sent.value==peers[0],"first attempt ahead of writable queue");
    require(!call(8,peers[0],"3").status,"queue from completion");
    sent=call(7,server);
    require(sent.status==11 && sent.value==peers[1],"ready peer before chained response");
    require(call(14,server).value==1 && call(5,peers[0]).status==0 && call(14,server).value==0,
            "closing a queued peer cancels its pending attempt and charge");
    require(!call(8,peers[1]).status,"queue empty response");
    sent=call(13,server);
    require(sent.status==11 && sent.value==peers[1],"empty send after cancellation");
    require(call(13,server).status==14,"no duplicate completion");
    require(!call(5,server).status,"close first write server");
    for (int fd:clients) ::close(fd);
}
// Exercise the compiler-facing ABI, including releases independent of the MIR
// register that originally owned the payload.
void native_reads() {
    auto* ctx=syntrel_blob_context_create(256,257);
    require(ctx!=nullptr,"receive context");
    auto* empty=syntrel_blob_from_bytes(ctx,nullptr,0,0);
    uint64_t code=0,value=0;
    auto call=[&](uint64_t op,uint64_t id) {
        return syntrel_tcp_exchange(ctx,empty,op,id,&code,&value);
    };
    auto release=[&](syntrel_blob* blob) {
        require(blob && !syntrel_blob_release_one(ctx,blob),"release native event");
    };
    release(call(6,0));
    const auto server=value;
    release(call(1,server));
    int fd=connect_local(value);
    uint64_t peer=0;
    auto receive=[&](uint64_t op,char tag) {
        std::string bytes(128,tag);
        bytes[10]='\0';
        require(::write(fd,bytes.data(),bytes.size())==128,"send native input");
        std::vector<syntrel_blob*> parts;
        std::string_view remaining(bytes);
        while (!remaining.empty()) {
            auto* part=call(op,server);
            if (!peer) peer=value;
            require(part && code==10 && value==peer,"native data event");
            std::string_view chunk(reinterpret_cast<const char*>(syntrel_blob_data(part)),
                                   syntrel_blob_byte_length(part));
            require(!chunk.empty() && remaining.starts_with(chunk),"native input bytes");
            parts.push_back(part);
            remaining.remove_prefix(chunk.size());
        }
        return parts;
    };
    auto first=receive(7,'a');
    auto second=receive(13+(1000ULL<<8),'b');
    require(::write(fd,"!",1)==1,"queue one byte over budget");
    code=value=0;
    require(!call(7,server) && code==10 && value==peer && syntrel_blob_status(ctx)==SYNTREL_BLOB_MEMORY &&
            syntrel_blob_live(ctx)==257,"failed input preserves live bytes and event identity");
    for (auto* part:second) release(part);
    auto third=receive(7,'c');
    require(syntrel_blob_index(first.front(),0,0)=='a',"first input outlives scratch reuse");
    for (auto* part:first) release(part);
    for (auto* part:third) release(part);
    release(call(5,server));
    release(empty);
    require(!syntrel_blob_live(ctx),"release native inputs");
    syntrel_blob_context_destroy(ctx);
    ::close(fd);
}
void queued_blobs() {
    constexpr uint64_t size=4096;
    auto* ctx=syntrel_blob_context_create(size,3*size+2);
    require(ctx!=nullptr,"blob context");
    auto* empty=syntrel_blob_from_bytes(ctx,nullptr,0,0);
    auto release=[&](syntrel_blob* value) {
        require(syntrel_blob_transfer(ctx,nullptr,0,&value,1)==SYNTREL_OK,"release blob");
    };
    auto invoke=[&](uint64_t op,uint64_t id,uint64_t expected,syntrel_blob* data=nullptr) {
        uint64_t code=0,value=0;
        auto* result=syntrel_tcp_exchange(ctx,data?data:empty,op,id,&code,&value);
        require(result && code==expected,"tcp ABI status");
        release(result);
        return value;
    };
    const auto server=invoke(6,500ULL<<16,0);
    const auto port=invoke(1,server,0);
    int clients[3];
    uint64_t peers[3];
    for (int i=0;i<3;++i) {
        clients[i]=connect_local(port);
        require(::write(clients[i],"x",1)==1,"connect queued peer");
        peers[i]=invoke(7,server,10);
    }
    const std::string bytes(size,'x');
    auto* payload=syntrel_blob_from_bytes(ctx,reinterpret_cast<const uint8_t*>(bytes.data()),size,0);
    require(payload!=nullptr,"create shared response");
    invoke(8,peers[0],0,payload);
    uint64_t pair_code=0,pair_number=0;
    require(!syntrel_tcp_pair(ctx,payload,payload,9,peers[1],&pair_code,&pair_number) &&
            syntrel_blob_status(ctx)==SYNTREL_BLOB_MEMORY,"pair exceeds remaining budget");
    require(syntrel_blob_live(ctx)==2*size+1 && invoke(14,server,0)==size,"no partial pair");
    invoke(9,peers[1],0,payload);
    invoke(8,peers[1],5,payload);
    require(invoke(14,server,0)==2*size,"busy leaves pending length unchanged");
    require(syntrel_blob_live(ctx)==3*size+1 && syntrel_blob_peak(ctx)==3*size+2,"charge per queued alias");
    uint64_t code=0,number=0;
    require(!syntrel_tcp_exchange(ctx,payload,8,peers[2],&code,&number) &&
            syntrel_blob_status(ctx)==SYNTREL_BLOB_MEMORY,"queue respects live limit");
    require(syntrel_blob_live(ctx)==3*size+1,"failed charge is transactional");
    release(payload);
    require(syntrel_blob_live(ctx)==2*size+1,"queue survives source release");
    std::set<uint64_t> pending{peers[0],peers[1]};
    for (int i=0;i<2;++i) {
        auto* result=syntrel_tcp_exchange(ctx,empty,7,server,&code,&number);
        require(result && pending.erase(number)==1 && code==(number==peers[0]?11u:12u),"sent or finished");
        release(result);
        require(syntrel_blob_live(ctx)==(1-i)*size+1,"unpin completed write");
    }
    for (int i=0;i<2;++i) {
        std::string received(size,'?');
        require(::recv(clients[i],received.data(),size,MSG_WAITALL)==size && received==bytes,"shared bytes intact");
    }
    auto check_pair=[&](size_t left,size_t right,bool notify) {
        std::string first(left,'h'),second(right,'b');
        if (left) first.back()='\0';
        if (right) second.front()='\xff';
        auto blob=[&](const std::string& part) {
            return syntrel_blob_from_bytes(ctx,reinterpret_cast<const uint8_t*>(part.data()),part.size(),0);
        };
        auto* header=blob(first);
        auto* body=blob(second);
        require(header && body,"create distinct spans");
        auto* queued=syntrel_tcp_pair(ctx,header,body,notify?8:27,peers[2],&code,&number);
        require(queued && !code,"queue distinct spans");
        release(queued);
        release(header);
        release(body);
        // Each empty blob costs one byte of live budget but no wire bytes.
        const auto charge=(left?left:1)+(right?right:1);
        require(syntrel_blob_live(ctx)==charge+1 && invoke(14,server,0)==left+right,
                "queue holds both parts after source release");
        if (notify) require(invoke(7,server,11)==peers[2],"one completion for both parts");
        invoke(13,server,14);
        require(syntrel_blob_live(ctx)==1 && !invoke(14,server,0),"completion releases both spans");
        if (!left && !right) return;
        std::string wire(left+right,'?');
        require(::recv(clients[2],wire.data(),wire.size(),MSG_WAITALL)==static_cast<ssize_t>(wire.size()) &&
                wire==first+second,"pair order and binary contents");
    };
    check_pair(0,0,true);
    check_pair(0,256,false);
    check_pair(256,0,true);
    check_pair(1,254,true);
    check_pair(1,255,false);
    check_pair(255,1,true);
    check_pair(128,129,false);
    check_pair(3,size,false);
    payload=syntrel_blob_from_bytes(ctx,reinterpret_cast<const uint8_t*>(bytes.data()),size,0);
    auto* timed=syntrel_tcp_pair(ctx,payload,payload,8,peers[2],&code,&number);
    require(timed && !code,"queue pair before timeout");
    release(timed);
    release(payload);
    std::this_thread::sleep_for(550ms);
    invoke(7,server,13);
    invoke(7,server,13);
    require(syntrel_blob_live(ctx)==1,"unpin timeout");
    require(invoke(14,server,0)==0,"clear retained byte counter on timeout");
    for (int fd:clients) ::close(fd);
    for (bool pair:{false,true}) {
        int fd=connect_local(port);
        require(::write(fd,"r",1)==1,"reset peer");
        auto peer=invoke(7,server,10);
        payload=syntrel_blob_from_bytes(ctx,reinterpret_cast<const uint8_t*>(bytes.data()),size,0);
        if (pair) {
            auto* queued=syntrel_tcp_pair(ctx,payload,payload,9,peer,&code,&number);
            require(queued && !code,"queue both spans before reset");
            release(queued);
        } else invoke(9,peer,0,payload);
        release(payload);
        linger abortive{1,0};
        require(::setsockopt(fd,SOL_SOCKET,SO_LINGER,&abortive,sizeof(abortive))==0,"reset on close");
        ::close(fd);
        require(invoke(7,server,12)==peer,"close while queued");
        require(invoke(14,server,0)==0 && syntrel_blob_live(ctx)==1,"unpin on peer close");
    }
    {
        int fd=connect_local(port);
        require(::write(fd,"q",1)==1 && ::shutdown(fd,SHUT_WR)==0,"half-close request");
        auto peer=invoke(7,server,10);
        auto* prefix=syntrel_blob_from_bytes(ctx,reinterpret_cast<const uint8_t*>("a"),1,0);
        auto* suffix=syntrel_blob_from_bytes(ctx,reinterpret_cast<const uint8_t*>("bc"),2,0);
        auto* queued=syntrel_tcp_pair(ctx,prefix,suffix,27,peer,&code,&number);
        require(queued && !code,"queue pair after half-close");
        release(queued);
        release(prefix);
        release(suffix);
        require(invoke(7,server,12)==peer,"deliver pair before EOF without Sent");
        char response[3];
        require(::recv(fd,response,3,MSG_WAITALL)==3 && std::string_view(response,3)=="abc",
                "half-close preserves both response spans");
        require(!invoke(14,server,0) && syntrel_blob_live(ctx)==1,"unpin on EOF");
        ::close(fd);
    }
    {
        int fd=connect_local(port);
        require(::write(fd,"x",1)==1,"reconnect");
        auto peer=invoke(7,server,10);
        payload=syntrel_blob_from_bytes(ctx,reinterpret_cast<const uint8_t*>(bytes.data()),size,0);
        auto* queued=syntrel_tcp_pair(ctx,payload,payload,27,peer,&code,&number);
        require(queued && !code,"queue pair sharing an allocation");
        release(queued);
        require(invoke(14,server,0)==2*size,"both buffers counted");
        release(payload);
        ::close(fd);
        invoke(5,server,0);
        require(syntrel_blob_live(ctx)==1,"unpin server close");
    }
    // A runtime error may abandon an active server before its defer runs.
    auto other=invoke(6,0,0);
    int fd=connect_local(invoke(1,other,0));
    require(::write(fd,"x",1)==1,"teardown peer");
    auto peer=invoke(7,other,10);
    invoke(8,peer,0,empty);
    release(empty);
    require(syntrel_blob_live(ctx)==1,"empty queued payload");
    syntrel_blob_context_destroy(ctx);
    ::close(fd);
}
}

int main(int argc,char** argv) {
    if (argc==2 && std::string_view(argv[1])=="--cancel") {
        for (int i=0;i<12;++i) std::printf("%lld\n",cancel_waiters());
        return 0;
    }
    cancel_waiters();
    inherited_listener();
    listener_group(2);
    listener_group(4);
    listener_group(5);
    listener_group(8);
    listener_group(32);
    outbound_local();
    registry_lifetime();
    stop_accepting();
    connection_limit();
    resized_file();
    receive_ownership();
    read_recheck();
    first_write();
    native_reads();
    queued_blobs();
    // Disconnect before the event loop accepts the first socket. A queued
    // reset must not stop the listener or discard the next connection.
    {
        lang::tcp::Context queued;
        auto listener=lang::tcp::exchange(queued,{},6,2000ULL<<16).value;
        auto port=lang::tcp::exchange(queued,{},1,listener).value;
        int first=connect_local(port);
        linger abortive{1,0};
        require(::setsockopt(first,SOL_SOCKET,SO_LINGER,&abortive,sizeof(abortive))==0,"queued reset");
        require(::write(first,"r",1)==1,"write before queued reset");
        ::close(first);
        int next=connect_local(port);
        require(::write(next,"g",1)==1,"write after queued reset");
        for (;;) {
            auto event=lang::tcp::exchange(queued,{},7,listener);
            if (event.status==10 && event.bytes=="g") break;
            require((event.status==10 && event.bytes=="r") || event.status==12,"survive queued reset");
        }
        ::close(next);
    }
    // Send part of the second span, then leave the client stalled until timeout.
    for (auto op : {8,27}) {
        lang::tcp::Context stalled;
        auto listener=lang::tcp::exchange(stalled,{},6,500ULL<<16).value;
        auto port=lang::tcp::exchange(stalled,{},1,listener).value;
        int client=connect_local(port);
        int limit=32768;
        require(::setsockopt(client,SOL_SOCKET,SO_RCVBUF,&limit,sizeof(limit))==0,"receive window");
        require(::write(client,"x",1)==1,"start stalled transfer");
        auto peer=lang::tcp::exchange(stalled,{},7,listener).value;
        struct Buffers {
            std::string header="header";
            std::string body=std::string(8*1024*1024,'z');
        };
        auto data=std::make_shared<Buffers>();
        auto pin=[](void* state) {
            auto& owner=*static_cast<std::shared_ptr<Buffers>*>(state);
            return std::shared_ptr<const char>(owner,owner->header.data());
        };
        require(lang::tcp::exchange(stalled,data->header,op,peer,{&data,pin},data->body).status==0,"queue large pair");
        std::weak_ptr<Buffers> retained=data;
        data.reset();
        auto event=lang::tcp::exchange(stalled,{},7,listener);
        require(event.status==13 && event.value==peer && retained.expired(),"expire partial pair");
        require(lang::tcp::exchange(stalled,{},14,listener).value==0,"release both lengths");
        char start[7];
        require(::recv(client,start,sizeof(start),MSG_WAITALL)==7 && std::string_view(start,7)=="headerz",
                "timeout after crossing buffer boundary");
        ::close(client);
    }
    lang::tcp::Context ctx;
    auto call=[&](uint64_t op,uint64_t id,std::string_view bytes={}) {
        return lang::tcp::exchange(ctx,bytes,op,id);
    };
    auto server=call(6,1000ULL<<16);
    require(server.status==0,"create server");
    auto port=call(1,server.value);
    require(port.status==0 && port.value,"port");
    auto wait=[&] { return call(7,server.value); };
    auto start=std::chrono::steady_clock::now();
    require(call(13+(30ULL<<8),server.value).status==14,"bounded idle wait");
    require(std::chrono::steady_clock::now()-start>=30ms,"early caller timeout");
    require(call(11,server.value).status==2,"no configured path");
    require(call(10,server.value,std::string_view("a\0b",3)).status==2,"invalid path");
    char path[]="/tmp/syntrel-watch-XXXXXX";
    int temp=::mkstemp(path);
    require(temp>=0,"watch fixture");
    ::close(temp);
    require(call(10,server.value,path).status==0,"watch file");
    require(call(12,server.value).value==0,"watch starts at current version");
    require(::unlink(path)==0,"remove watched file");
    require(call(12,server.value).value==1 && call(12,server.value).value==1,"probe without consuming");
    require(call(11,server.value).status==14 && call(12,server.value).value==0,"consume once");
    std::vector<int> clients;
    std::set<uint64_t> peers;
    // More clients than fit in one kernel event batch.
    for (int i=0;i<80;++i) {
        int fd=connect_local(port.value);
        clients.push_back(fd);
        require(::write(fd,"a",1)==1,"setup write");
        auto event=wait();
        require(event.status==10 && event.bytes=="a" && peers.insert(event.value).second,"accept");
    }
    // Drain every batch, including the final short one, before testing
    // expiration with a second wave of queued bytes.
    auto unread=peers;
    for (int fd:clients) require(::write(fd,"d",1)==1,"queue all peers");
    while (!unread.empty()) {
        auto event=wait();
        require(event.status==10 && event.bytes=="d" && unread.erase(event.value)==1,
                "deliver each ready peer once across batches");
    }
    // Refresh the oldest peer after registry growth. Its deadline must
    // move behind every untouched peer, even with buffered read events.
    // Fix another peer's deadline just before the refresh. Even after
    // repeated drain and send it must still expire before refreshed.
    const auto draining=*peers.rbegin();
    require(!call(35,draining).status,"begin final interval");
    const auto refreshed=*peers.begin();
    require(call(8,refreshed,"ok").status==0,"refresh oldest peer");
    require(call(35,refreshed).status==5,"cannot start drain mid-write");
    auto sent_first=wait();
    require(sent_first.status==11 && sent_first.value==refreshed,"complete refresh");
    require(!call(35,draining).status,"repeat drain");
    require(!call(8,draining,"final").status,"draining peer can still write");
    auto final_write=wait();
    require(final_write.status==11 && final_write.value==draining,"complete final write");
    for (int fd:clients) require(::write(fd,"b",1)==1,"batch write");
    auto one=wait();
    require(one.status==10 && one.bytes=="b","ready batch");
    // All remaining buffered readiness notifications are now stale.
    std::this_thread::sleep_for(1050ms);
    const auto highest=*peers.rbegin();
    while (!peers.empty()) {
        auto event=wait();
        require(event.status==13 && peers.erase(event.value)==1,"expire exactly once");
        require((event.value==refreshed)==peers.empty(),"refreshed peer expires last");
        require(call(35,event.value).status==4,"cannot drain a stale peer");
        require(call(8,event.value,"late").status==4,"stale peer");
    }
    for (int fd:clients) ::close(fd);
    int fresh=connect_local(port.value);
    require(::write(fresh,"c",1)==1,"fresh write");
    auto current=call(13+(500ULL<<8),server.value);
    require(current.status==10 && current.value>highest && current.bytes=="c","skip stale events");
    require(call(13,server.value).status==14,"empty poll preserves connection");
    // Check repeated switching in both directions and replacement of deadlines.
    for (int i=0;i<100;++i) {
        require(call(8,current.value,"s").status==0,"queue");
        auto sent=wait();
        require(sent.status==11 && sent.value==current.value,"send completion");
        char c;
        require(::read(fresh,&c,1)==1 && c=='s',"client read");
        require(::write(fresh,"r",1)==1,"client write");
        auto read=wait();
        require(read.status==10 && read.value==current.value && read.bytes=="r","resume read");
    }
    require(call(5,server.value).status==0,"close server");
    require(call(8,current.value,"closed").status==4,"close peers with server");
    ::close(fresh);
}
