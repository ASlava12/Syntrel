#include "lang/child_process.hpp"
#include "lang/task_runtime.h"
#include <array>
#include <atomic>
#include <thread>
#include <cerrno>
#include <fcntl.h>
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>

using namespace lang::child_process;
using Kind=Read::Kind;

namespace {
void require(bool ok,const char* what) {
    if (!ok) {
        std::fprintf(stderr,"child reader: %s\n",what);
        std::abort();
    }
}

std::string_view arg(const void* data,std::size_t) {
    return static_cast<const char*>(data);
}

void write_all(int fd,std::string_view bytes) {
    while (!bytes.empty()) {
        auto n=::write(fd,bytes.data(),bytes.size());
        if (n<0 && errno==EINTR) continue;
        if (n<=0) std::_Exit(91);
        bytes.remove_prefix(n);
    }
}

int child(std::string_view mode) {
    if (mode=="hold") {
        write_all(1,std::to_string(::getpid())+"\n");
        for (;;) ::pause();
    }
    if (mode=="flood") {
        std::string block(8192,'x');
        for (;;) write_all(1,block);
    }
    if (mode=="error") {
        write_all(2,std::string(8193,'e'));
        return 0;
    }
    if (mode=="duplex") {
        write_all(2,std::string(262144,'e'));
        char buf[4096];
        while (auto n=::read(0,buf,sizeof(buf))) {
            if (n<0) return 92;
            write_all(1,{buf,static_cast<std::size_t>(n)});
        }
        return 37;
    }
    return 93;
}

void reaped(pid_t pid) {
    require(pid>0 && ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,"child not reaped");
}
pid_t started(Reader& reader) {
    std::string pid;
    while (!pid.ends_with('\n')) {
        auto event=reader.next();
        require(event.kind==Kind::Data,"missing PID while child is alive");
        pid+=event.bytes;
    }
    return std::stoi(pid);
}
}

int main(int argc,char** argv) {
    if (argc>1) return child(argv[1]);
    Command hold{argv[0],"hold",1,arg};
    Reader reader;
    auto first=reader.open(hold,"",5000);
    if (first.status==SYNTREL_CHILD_UNAVAILABLE) return 77;
    require(first.status==SYNTREL_CHILD_OK,"launch");
    auto pid=started(reader);
    require(reader.next(0).kind==Kind::Pending,"nonblocking poll");
    require(reader.next(10).kind==Kind::Pending,"bounded poll");
    require(reader.open(hold,"").status!=SYNTREL_CHILD_OK,"replace active child");
    reader.close();
    reader.close();
    reaped(pid);
    require(reader.next().kind==Kind::Failed,"closed reader");
    {
        Reader scope;
        require(scope.open(hold,"",5000).status==SYNTREL_CHILD_OK,"scope launch");
        pid=started(scope);
    }
    reaped(pid);
    auto descriptors=[] {
        std::array<bool,256> open{};
        for (std::size_t fd=0;fd<open.size();++fd)
            open[fd]=::fcntl(static_cast<int>(fd),F_GETFD)>=0;
        return open;
    };
    auto initial=descriptors();
    // Two workers borrow the same cancellation notification. Neither may
    // drain it or leave a stopped child behind on a propagated failure.
    struct Group {
        Command command;
        std::atomic<unsigned> ready{0};
        std::array<bool,2> stopped{};
    } group{hold};
    auto worker=[](void* context,uint32_t index)->uint32_t {
        auto& g=*static_cast<Group*>(context);
        if (!index) {
            while (g.ready.load()!=2) std::this_thread::yield();
            return 1;
        }
        Reader r;
        require(r.open(g.command,"",3000).status==SYNTREL_CHILD_OK,"worker launch");
        auto child_pid=started(r);
        ++g.ready;
        auto event=r.next();
        reaped(child_pid);
        g.stopped[index-1]=event.kind==Kind::Failed && event.error==SYNTREL_CHILD_UNAVAILABLE &&
            syntrel_task_cancelled() && r.open(g.command,"",3000).status==SYNTREL_CHILD_UNAVAILABLE;
        return 0;
    };
    require(!syntrel_tasks_run(worker,&group,3),"worker group");
    require(group.stopped[0] && group.stopped[1],"cancel all waiting readers");
    require(descriptors()==initial,"worker descriptor leak");
    // The second argument lookup follows validation and the first spawn.
    // Cancel while the second stage is still preparing its argument list.
    struct Pipeline {
        Command first;
        mutable std::atomic<unsigned> lookups{0};
        syntrel_child_status status=SYNTREL_CHILD_OK;
    } chain{hold};
    auto launch=[](void* context,uint32_t index)->uint32_t {
        auto& p=*static_cast<Pipeline*>(context);
        if (!index) {
            while (p.lookups.load()<2) std::this_thread::yield();
            return 1;
        }
        Command second{p.first.executable,&p,1,[](const void* opaque,std::size_t)->std::string_view {
            auto& stage=*static_cast<const Pipeline*>(opaque);
            if (++stage.lookups==2)
                while (!syntrel_task_cancelled()) std::this_thread::yield();
            return "hold";
        }};
        std::array stages{p.first,second};
        p.status=pipeline(stages,3000,UINT64_MAX,UINT64_MAX,"").status;
        return 0;
    };
    require(!syntrel_tasks_run(launch,&chain,2),"pipeline group");
    require(chain.status==SYNTREL_CHILD_UNAVAILABLE,"cancel during launch");
    require(::waitpid(-1,nullptr,WNOHANG)==-1 && errno==ECHILD,"pipeline child left behind");
    require(descriptors()==initial,"pipeline descriptor leak");
    for (int i=0;i<8;++i) {
        require(reader.open({argv[0],"flood",1,arg},"",5000).status==SYNTREL_CHILD_OK,"flood launch");
        require(reader.next().kind==Kind::Data,"flood data");
        reader.close();
        require(reader.next(0).kind==Kind::Failed,"data after cancellation");
    }
    require(descriptors()==initial,"descriptor leak");
    require(reader.open(hold,"",0).status==SYNTREL_CHILD_TIMED_OUT,"zero deadline");
    require(reader.open(hold,"",500).status==SYNTREL_CHILD_OK,"deadline launch");
    pid=started(reader);
    require(reader.next().error==SYNTREL_CHILD_TIMED_OUT,"overall deadline");
    reaped(pid);

    Command duplex{argv[0],"duplex",1,arg};
    std::string input(524288,'x');
    for (std::size_t i=0;i<input.size();++i) input[i]=static_cast<char>(i%251);
    require(reader.open(duplex,input,5000,input.size()).status==SYNTREL_CHILD_OK,"duplex launch");
    std::string bytes;
    for (;;) {
        auto event=reader.next();
        if (event.kind==Kind::Finished) {
            require(!event.exit.signaled && event.exit.code==37,"exit status");
            break;
        }
        require(event.kind==Kind::Data && !event.bytes.empty() && event.bytes.size()<=8192,"bounded chunk");
        bytes+=event.bytes;
    }
    require(bytes==input,"binary roundtrip");
    require(reader.open(duplex,input,5000,input.size()-1).status==SYNTREL_CHILD_OK,"limited launch");
    Read event;
    do {event=reader.next();} while (event.kind==Kind::Data);
    require(event.error==SYNTREL_CHILD_OUTPUT_LIMIT,"cumulative stdout");
    require(reader.open({argv[0],"error",1,arg},"",5000,8192).status==SYNTREL_CHILD_OK,"stderr launch");
    require(reader.next().error==SYNTREL_CHILD_OUTPUT_LIMIT,"cumulative stderr");
    require(reader.open({"",nullptr,0,nullptr},"").status==SYNTREL_CHILD_INVALID_PATH,"bad path");
}
