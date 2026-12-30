#include "lang/child_process.hpp"
#include <array>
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
