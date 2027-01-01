#include "../runtime/task_cancellation.hpp"
#include <thread>
#include <sys/stat.h>
#include "../runtime/task_scope.hpp"
#include "../runtime/task_start.hpp"
#include <poll.h>
#include <cerrno>
#include "lang/files.hpp"
#include "lang/utf8.hpp"
#include "lang/task_runtime.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <unistd.h>
#include <fcntl.h>

// Compare every split of multibyte tails with the whole-value scanner.
// Each read must return a complete valid prefix, including with size=1.
static bool text_streams() {
    char path[]="utf8-XXXXXX";
    int fd=mkstemp(path);
    if (fd<0) return false;
    struct Cleanup {
        int fd;
        const char* path;
        ~Cleanup() {close(fd);unlink(path);}
    } cleanup{fd,path};
    for (std::string suffix:{"","😀é中","\x80","\xc0\x80","\xe0\x9f","\xed\xa0","\xf4\x90",
                            "\xf1","\xf1\x80","\xf1\x80\x80","\xf1\x80x","\xf1\x80\x80x"}) {
        for (unsigned padding=0;padding<8;++padding) {
            std::string source=std::string(padding,'a')+'\0'+"é中😀"+suffix;
            auto expected=lang::utf8::scan(source).error;
            if (ftruncate(fd,0) || pwrite(fd,source.data(),source.size(),0)!=static_cast<ssize_t>(source.size())) return false;
            for (unsigned size=1;size<=12;++size) {
                lang::files::Streams streams;
                if (!lang::files::begin(streams,path,size,12)) return false;
                uint64_t remaining=source.size();
                std::string prefix;
                for (;;) {
                    auto block=lang::files::next_text(streams,12,remaining);
                    if (block.status!=SYNTREL_FILE_OK || block.bytes.empty()) {
                        if (expected) {
                            if (block.status!=SYNTREL_FILE_INVALID_UTF8 || block.offset!=*expected) return false;
                        } else if (block.status!=SYNTREL_FILE_OK || remaining) return false;
                        break;
                    }
                    if (lang::utf8::scalar_count(block.bytes)!=block.scalars ||
                        block.bytes.size()>std::max(size,4u)) return false;
                    prefix+=block.bytes;
                    if (prefix.size()>source.size()) return false;
                }
                if (prefix!=source.substr(0,expected.value_or(source.size()))) return false;
            }
        }
    }
    // Counts belong to the bytes delivered, after CRLF removal. A raw
    // read of the same file must not mark arbitrary bytes as valid UTF-8.
    {
        std::string source="é中😀\r\n\n";
        if (ftruncate(fd,0) || pwrite(fd,source.data(),source.size(),0)!=static_cast<ssize_t>(source.size())) return false;
        uint64_t remaining=3*source.size();
        auto text=lang::files::read(path,64,64,remaining,true);
        auto raw=lang::files::read(path,64,64,remaining,false);
        if (text.status!=SYNTREL_FILE_OK || raw.status!=SYNTREL_FILE_OK ||
            text.scalars!=6 || raw.scalars!=UINT64_MAX || text.bytes!=source || raw.bytes!=source) return false;
        lang::files::Streams streams;
        if (!lang::files::begin(streams,path,64,64)) return false;
        auto line=lang::files::next_line(streams,64,remaining);
        auto empty=lang::files::next_line(streams,64,remaining);
        lang::files::end(streams);
        if (line.status!=SYNTREL_FILE_OK || line.scalars!=3 || line.bytes!="é中😀" ||
            empty.status!=SYNTREL_FILE_OK || !empty.empty_line || empty.scalars!=0 || remaining) return false;
    }
    // A one-byte prefix must not keep an entire failed read alive. The
    // file budget still includes every byte read, including the bad tail.
    constexpr std::size_t block=1024*1024;
    for (std::size_t split:{1u,257u,65536u}) {
        std::string source(block,'a');
        source[split]=static_cast<char>(0xff);
        if (pwrite(fd,source.data(),block,0)!=static_cast<ssize_t>(block)) return false;
        lang::files::Streams streams;
        if (!lang::files::begin(streams,path,block,block)) return false;
        uint64_t remaining=block;
        auto prefix=lang::files::next_text(streams,block,remaining);
        auto error=lang::files::next_text(streams,block,remaining);
        auto end=lang::files::next_text(streams,block,remaining);
        lang::files::end(streams);
        if (prefix.status!=SYNTREL_FILE_OK || prefix.bytes!=source.substr(0,split) || prefix.scalars!=split || remaining ||
            error.status!=SYNTREL_FILE_INVALID_UTF8 || error.offset!=split ||
            end.status!=SYNTREL_FILE_OK || !end.bytes.empty()) return false;
        if (prefix.bytes.capacity()>std::max<std::size_t>(64,2*split)) {
            std::fprintf(stderr,"retained %zu bytes for %zu-byte prefix\n",prefix.bytes.capacity(),split);
            return false;
        }
    }
    return true;
}

static bool standard_input() {
    int saved=::dup(STDIN_FILENO);
    int input[2];
    if (::pipe(input)<0) return false;
    struct Restore {
        int saved;
        ~Restore() {
            if (saved<0) ::close(STDIN_FILENO);
            else {::dup2(saved,STDIN_FILENO);::close(saved);}
        }
    } restore{saved};
    if (::dup2(input[0],STDIN_FILENO)<0) return false;
    if (input[0]!=STDIN_FILENO) ::close(input[0]);
    std::string source="a🌳Z";
    auto count=::write(input[1],source.data(),source.size());
    ::close(input[1]);
    if (count!=static_cast<ssize_t>(source.size())) return false;
    lang::files::Streams streams;
    uint64_t remaining=source.size();
    if (!lang::files::begin_stdin(streams,3,4,false) ||
        lang::files::next(streams,4,remaining).status!=SYNTREL_FILE_UNAVAILABLE) return false;
    lang::files::end(streams);
    if (!lang::files::begin_stdin(streams,3,4,true) ||
        lang::files::next_text(streams,4,remaining).bytes!="a" || remaining!=3) return false;
    if (!lang::files::begin_stdin(streams,1,4,true) ||
        lang::files::next(streams,4,remaining).status!=SYNTREL_FILE_UNAVAILABLE) return false;
    lang::files::end(streams);
    lang::files::end(streams);
    if (!lang::files::begin_stdin(streams,1,4,true) ||
        lang::files::next_text(streams,4,remaining).bytes!="🌳" || remaining!=1) return false;
    streams.reset();
    char last=0;
    if (::read(STDIN_FILENO,&last,1)!=1 || last!='Z') return false;

    // The byte reader must see everything the text reader did not emit.
    // Retry the same invalid sequence once, including a partial scalar that
    // straddles the boundary between cached lines() input and descriptor I/O.
    for (unsigned size:{1u,2u,3u,8u,64u}) {
        for (std::string damage:{"\xfftail","\xf0\x9fX\n","\xed\xa0\x80","\xf0\x9f","\xf0\x9f\x8c"}) {
            if (::pipe(input)<0 || ::dup2(input[0],STDIN_FILENO)<0) return false;
            ::close(input[0]);
            source="h\nabc"+damage;
            if (::write(input[1],source.data(),6)!=6) return false;
            streams.reset();
            remaining=source.size();
            if (!lang::files::begin_stdin(streams,1,64,true) ||
                lang::files::next_line(streams,64,remaining).bytes!="h") return false;
            lang::files::end(streams);
            if (::write(input[1],source.data()+6,source.size()-6)!=static_cast<ssize_t>(source.size()-6))
                return false;
            ::close(input[1]);
            for (unsigned attempt=0;attempt<2;++attempt) {
                if (!lang::files::begin_stdin(streams,size,64,true)) return false;
                std::string valid;
                for (;;) {
                    auto part=lang::files::next_text(streams,64,remaining);
                    if (part.status==SYNTREL_FILE_INVALID_UTF8) {
                        if (part.offset!=valid.size() || valid!=(attempt?"":"abc")) return false;
                        break;
                    }
                    if (part.status!=SYNTREL_FILE_OK || part.bytes.empty()) return false;
                    valid+=part.bytes;
                }
                lang::files::end(streams);
            }
            if (!lang::files::begin_stdin(streams,2,64,true)) return false;
            std::string recovered;
            for (;;) {
                auto part=lang::files::next(streams,64,remaining);
                if (part.status!=SYNTREL_FILE_OK) return false;
                if (part.bytes.empty()) break;
                recovered+=part.bytes;
            }
            lang::files::end(streams);
            if (recovered!=damage || remaining) return false;
        }
    }

    // Vary live headroom to exercise scratch allocation, growth, reuse
    // and fallback. Previously returned values must remain independent.
    if (::pipe(input)<0) return false;
    if (::dup2(input[0],STDIN_FILENO)<0) return false;
    ::close(input[0]);
    struct Writer {int fd; ~Writer(){::close(fd);}} writer{input[1]};
    constexpr uint64_t size=4*1024*1024;
    remaining=size*2;
    if (!lang::files::begin_stdin(streams,size,size,true)) return false;
    std::string first(512,'a');
    if (::write(writer.fd,first.data(),first.size())!=512) return false;
    auto held=lang::files::next(streams,128*1024,remaining);
    if (held.status!=SYNTREL_FILE_OK || held.bytes!=first) return false;
    for (uint64_t live:{size,size,size/2,uint64_t(2)}) {
        if (::write(writer.fd,"\0x",2)!=2) return false;
        auto chunk=lang::files::next(streams,live,remaining);
        if (chunk.status!=SYNTREL_FILE_OK || chunk.bytes!=std::string("\0x",2)) return false;
    }
    lang::files::end(streams);
    if (held.bytes!=first || remaining!=size*2-512-8) return false;

    // A timeout cannot consume the byte budget or turn into EOF.
    if (!lang::files::begin_stdin(streams,16,16,true,40)) return false;
    auto before=std::chrono::steady_clock::now();
    auto idle=lang::files::next(streams,16,remaining);
    auto elapsed=std::chrono::steady_clock::now()-before;
    if (idle.status!=SYNTREL_FILE_TIMED_OUT || !idle.bytes.empty() ||
        elapsed<std::chrono::milliseconds(30) || elapsed>std::chrono::seconds(3) ||
        remaining!=size*2-512-8) return false;
    lang::files::end(streams);
    if (::write(writer.fd,"x",1)!=1 || !lang::files::begin_stdin(streams,16,16,true,0)) return false;
    if (lang::files::next(streams,16,remaining).bytes!="x") return false;
    lang::files::end(streams);
    if (remaining!=size*2-512-9) return false;
    const std::string records="\r\n1234\r\n12345\n";
    remaining=records.size();
    if (::write(writer.fd,records.data(),records.size())!=static_cast<ssize_t>(records.size()) ||
        !lang::files::begin_stdin(streams,1,4,true,100)) return false;
    if (!lang::files::next_line(streams,4,remaining).empty_line ||
        lang::files::next_line(streams,4,remaining).bytes!="1234" ||
        lang::files::next_line(streams,4,remaining).status!=SYNTREL_FILE_TOO_LARGE) return false;
    lang::files::end(streams);
    if (!lang::files::begin_stdin(streams,6,6,true,100)) return false;
    return lang::files::next(streams,6,remaining).bytes=="12345\n" && remaining==0;
}

static bool cancel_notification() {
    lang::tasks::Start early(2);
    early.cancel();
    if (early.cancel_fd()!=-1) return false;
    int fd;
    {
        lang::tasks::Start group(3);
        fd=group.cancel_fd();
        if (fd<=STDERR_FILENO || group.cancel_fd()!=fd || fcntl(fd,F_GETFD)!=FD_CLOEXEC) return false;
        pollfd wake{fd,POLLIN,0};
        group.leave();
        if (::poll(&wake,1,0)!=0) return false;
        group.cancel();
        group.cancel();
        // Both existing and late observers must still see the same signal.
        for (int i=0;i<3;++i) {
            wake.revents=0;
            if (::poll(&wake,1,0)!=1 || !(wake.revents&POLLIN)) return false;
        }
    }
    return fcntl(fd,F_GETFD)==-1 && errno==EBADF;
}

static bool cancelled_file_writes() {
    char path[]="commit-XXXXXX";
    int fd=mkstemp(path);
    if (fd<0) return false;
    struct Cleanup {
        int fd;
        const char* path;
        ~Cleanup() { close(fd); unlink(path); }
    } cleanup{fd,path};
    if (write(fd,"old",3)!=3) return false;
    struct Worker {
        lang::tasks::Cancellation stop;
        lang::tasks::Cancellation* previous=lang::tasks::cancellation;
        Worker() { lang::tasks::cancellation=&stop; }
        ~Worker() { lang::tasks::cancellation=previous; }
    };
    for (bool replace : {true,false}) {
        Worker worker;
        struct Supply {
            lang::tasks::Cancellation& stop;
            int send_pass;
            mutable int pass=0;
        } supply{worker.stop,replace?3:2};
        // One measurement per commit and an extra one for staged publication.
        // The seventeenth block follows a full writev batch.
        lang::files::Blocks blocks{&supply,17,[](const void* source,std::size_t i)->std::string_view {
            auto& data=*static_cast<const Supply*>(source);
            if (!i) ++data.pass;
            if (i==16 && data.pass==data.send_pass)
                std::thread([&]{data.stop.request();}).join();
            return "x";
        }};
        uint64_t remaining=20;
        auto status=lang::files::commit_blocks(path,blocks,remaining,3,"old",replace);
        if (!worker.stop.requested() || remaining ||
            status!=(replace?SYNTREL_FILE_UNAVAILABLE:SYNTREL_FILE_OK)) return false;
        struct stat original{},current{};
        if (fstat(fd,&original) || stat(path,&current) || current.st_ino!=original.st_ino) return false;
        char buf[21];
        auto expected=std::string("old")+std::string(replace?0:17,'x');
        if (pread(fd,buf,sizeof buf,0)!=static_cast<ssize_t>(expected.size()) ||
            std::string_view(buf,expected.size())!=expected) return false;
    }
    if (unlink(path)) return false;
    Worker worker;
    worker.stop.request();
    uint64_t remaining=3;
    return lang::files::append(path,"abc",remaining,0)==SYNTREL_FILE_UNAVAILABLE &&
           remaining==3 && access(path,F_OK)==-1 && errno==ENOENT;
}

int main() {
    if (!cancelled_file_writes()) return 12;
    if (!cancel_notification()) return 6;
    if (!text_streams()) return 10;
    if (!standard_input()) return 11;
    // The first task cannot complete until the second has started.
    // The second cannot complete until the parent observes the first.
    std::atomic<bool> started{},cancelled{},cleaned{},timed_out{};
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    auto wait=[&](const std::atomic<bool>& flag) {
        while (!flag.load()) {
            if (std::chrono::steady_clock::now()>=deadline) {timed_out=true;break;}
            std::this_thread::yield();
        }
    };
    unsigned joins=0;
    lang::tasks::run_group(2,[&](unsigned i) {
        if (!i) wait(started);
        else {started=true;wait(cancelled);cleaned=true;}
    },[&](unsigned i) {++joins;return i==0;},[&]{cancelled=true;});
    if (timed_out || !cleaned || joins!=1) return 1;

    const auto* inactive=syntrel_task_cancel_flag();
    if (!inactive || *inactive) return 5;
    struct Probe {
        std::atomic<bool> running{},stopped{};
        std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    } probe;
    auto worker=[](void* context,uint32_t index)->uint32_t {
        auto& p=*static_cast<Probe*>(context);
        if (index==0) {
            while (!p.running && std::chrono::steady_clock::now()<p.deadline) std::this_thread::yield();
            return p.running?1:0;
        }
        const auto* flag=syntrel_task_cancel_flag();
        if (!flag) return 1;
        auto cached=[flag] {return __atomic_load_n(flag,__ATOMIC_RELAXED);};
        if (cached()) return 1;
        p.running=true;
        while (!cached() && std::chrono::steady_clock::now()<p.deadline)
            std::this_thread::yield();
        p.stopped=cached() && syntrel_task_cancelled();
        return 0;
    };
    if (syntrel_tasks_run(worker,&probe,2) || !probe.stopped || syntrel_task_cancelled()) return 5;
    if (syntrel_task_cancel_flag()!=inactive || *inactive) return 5;
    char path[]="group-XXXXXX";
    int fd=mkstemp(path);
    if (fd<0) return 2;
    auto written=write(fd,"1234",4);
    close(fd);
    if (written!=4) {unlink(path);return 3;}
    // A failed invocation may skip explicit closes. Opening a new
    // descriptor after teardown must reuse the lowest free slot.
    auto* context=syntrel_blob_context_create(4,4);
    if (!context) return 6;
    auto* bytes=reinterpret_cast<const uint8_t*>(path);
    if (!syntrel_stream_begin(context,bytes,std::string_view(path).size(),2)) return 70;
    auto stale=syntrel_stream_bind(context,SYNTREL_READ_BYTES,UINT64_MAX);
    syntrel_stream_end(context);
    if (!syntrel_stream_begin(context,bytes,std::string_view(path).size(),2)) return 71;
    auto live=syntrel_stream_bind(context,SYNTREL_READ_BYTES,UINT64_MAX);
    if (syntrel_stream_bind(context,SYNTREL_HANDOFF_BYTES,UINT64_MAX)!=live ||
        syntrel_stream_bind(context,SYNTREL_HANDOFF_TEXT,UINT64_MAX)) return 74;
    uint64_t bind_credit=4;
    syntrel_file_result result{};
    if (!stale || !live || stale==live || syntrel_reader_next(context,&bind_credit,&result,stale,0) ||
        result.status!=SYNTREL_FILE_UNAVAILABLE || bind_credit!=4) return 72;
    if (syntrel_reader_next(context,&bind_credit,&result,live,1) ||
        result.status!=SYNTREL_FILE_UNAVAILABLE || bind_credit!=4) return 73;
    syntrel_stream_end(context);
    for (unsigned i=0;i<2;++i) {
        if (!syntrel_stream_begin(context,bytes,std::string_view(path).size(),2)) return 7;
        uint64_t credit=2;
        uint32_t status=0;
        auto* v=syntrel_stream_next(context,&credit,&status);
        if (!v || credit || status || syntrel_blob_byte_length(v)!=2 || syntrel_blob_data(v)[0]!='1') return 8;
    }
    syntrel_blob_context_destroy(context);
    int reopened=::open(path,O_RDONLY);
    if (reopened!=fd) return 9;
    ::close(reopened);
    std::string_view names[]={path,path};
    lang::files::ReadResult results[2]{};
    uint64_t remaining=7;
    lang::files::read_group(names,2,3,false,8,8,remaining,results);
    bool limited=remaining==3 && results[0].bytes=="1234" && results[1].status==SYNTREL_FILE_BUDGET;
    remaining=10;
    lang::files::read_group(names,2,3,false,8,7,remaining,results);
    limited=limited && remaining==6 && results[0].bytes=="1234" && results[1].status==SYNTREL_FILE_MEMORY;
    std::string_view invalid[]={"",path};
    remaining=11;
    lang::files::read_group(invalid,2,3,true,8,8,remaining,results);
    limited=limited && remaining==6 && results[0].status==SYNTREL_FILE_INVALID_PATH;
    remaining=8;
    lang::files::read_group(names,2,3,false,8,8,remaining,results);
    unlink(path);
    if (!limited || remaining || results[0].bytes!="1234" || results[1].bytes!="1234") return 4;
}
