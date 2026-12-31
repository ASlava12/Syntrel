#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#endif
#include "lang/tcp.hpp"
#include "lang/files.hpp"
#include "task_cancellation.hpp"
#include "task_start.hpp"
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <thread>
#include <cstring>
#include "lang/file_runtime.h"
#include "blob_storage.hpp"
#include <map>
#include <chrono>
#include <climits>
#include <charconv>
#include <cstdlib>
#include <list>
#include <variant>
#include <algorithm>
#include <cerrno>
#include <utility>
#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <dirent.h>
#include <termios.h>
#include <sys/file.h>
#include <time.h>
#ifdef __APPLE__
#include <libproc.h>
#endif
#include "tcp_ready.hpp"
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>
#elif defined(_WIN32)
#include "tcp_ready.hpp"
#include "tcp_windows.hpp"
#endif

namespace lang::tcp {
struct NativeBuffers {
    syntrel_blob_context* context;
    syntrel_blob* first;
    syntrel_blob* second;
    bool failed=false;
    // A present null result preserves the allocation error and event metadata.
    std::optional<syntrel_blob*> received{};

    struct Release {
        syntrel_blob_context* context;
        syntrel_blob* second;
        void operator()(syntrel_blob* first) const noexcept {
            syntrel_blob_release_pair(context,first,second);
        }
    };
    using Pin=std::unique_ptr<syntrel_blob,Release>;
    Pin pin() {
        // A null second slot costs nothing. Equal handles are charged twice.
        failed=syntrel_blob_retain_pair(context,first,second)!=SYNTREL_OK;
        return Pin(failed?nullptr:first,Release{context,second});
    }
    static std::shared_ptr<const char> retain(void* state) {
        auto pin=static_cast<NativeBuffers*>(state)->pin();
        if (!pin) return {};
        auto* ptr=reinterpret_cast<const char*>(syntrel_blob_data(pin.get()));
        return {std::shared_ptr<syntrel_blob>(std::move(pin)),ptr};
    }
};

#if defined(__unix__) || defined(__APPLE__) || defined(_WIN32)
namespace {
using Clock=std::chrono::steady_clock;
#ifdef _WIN32
constexpr NativeSocket invalid_socket=INVALID_SOCKET;
void close_socket(NativeSocket fd) { ::closesocket(fd); }
#else
constexpr NativeSocket invalid_socket=-1;
void close_socket(NativeSocket fd) { ::close(fd); }
#ifdef MSG_NOSIGNAL
constexpr int send_flags=MSG_NOSIGNAL;
#else
constexpr int send_flags=0;
#endif
ssize_t send_bytes(int fd,const char* data,size_t n) { return ::send(fd,data,n,send_flags); }
#endif

struct Descriptor {
    NativeSocket fd;
    explicit Descriptor(NativeSocket fd):fd(fd) {}
    Descriptor(Descriptor&& other) noexcept:fd(std::exchange(other.fd,invalid_socket)) {}
    ~Descriptor() { if (fd!=invalid_socket) close_socket(fd); }
};
#ifndef _WIN32
// Observe the path, not an open descriptor: rename replaces its inode.
struct FileMark {
    // 32-bit Bionic exposes wider stat fields than dev_t and ino_t.
    using Stat=struct stat;
    decltype(Stat::st_dev) device{};
    decltype(Stat::st_ino) inode{};
    decltype(Stat::st_size) size{};
    time_t modified{}, changed{};
    long modified_ns{}, changed_ns{};
    int error{};
    bool operator==(const FileMark&) const = default;
};
FileMark mark(const std::string& path) {
    struct stat info{};
    int result;
    do { result=::stat(path.c_str(),&info); } while (result<0 && errno==EINTR);
    if (result<0) {
        FileMark missing;
        missing.error=errno;
        return missing;
    }
#ifdef __APPLE__
    const auto m=info.st_mtimespec, c=info.st_ctimespec;
#else
    const auto m=info.st_mtim, c=info.st_ctim;
#endif
    return {info.st_dev,info.st_ino,info.st_size,m.tv_sec,c.tv_sec,m.tv_nsec,c.tv_nsec,0};
}
#endif
// At most one file operation per reactor. Only a read needs a size handshake.
// Reuse the wake pipe and thread for consecutive writes. Input stays
// pinned until completion under mutex, or until join on cancellation.
struct FileJob {
#ifdef _WIN32
    // A worker cannot publish completion before the read size is approved.
    std::atomic<char> pending{};
#else
    Descriptor receive{-1}, notify{-1};
#endif
    std::mutex mutex;
    std::condition_variable decision;
    tasks::Cancellation stop;
    bool approved=false, writing=false;
    uint64_t size=0;
    uint64_t credits=UINT64_MAX;
    files::ReadResult result{SYNTREL_FILE_UNAVAILABLE};
    std::shared_ptr<void> reservation;
    std::shared_ptr<const char> input_owner;
    std::thread worker;
    Commit next;
    std::optional<ReadRange> range;
    bool delivered=false;
    bool replacing=false;
    size_t input_size=0;
    bool submitted=false, complete=false;

    ~FileJob() { finish(nullptr); }
    void finish(uint64_t* remaining) {
        if (worker.joinable()) {
            {
                std::lock_guard lock(mutex);
                stop.request();
            }
            decision.notify_one();
            worker.join();
        }
        refund(remaining);
    }
    void refund(uint64_t* remaining) {
        if (approved && remaining && *remaining!=UINT64_MAX) *remaining+=credits;
        approved=false;
    }
    void wake(char phase) {
#ifdef _WIN32
        pending.store(phase);
#else
        while (::write(notify.fd,&phase,1)<0 && errno==EINTR) {}
#endif
    }
    static bool permit(void* state,uint64_t size) {
        auto& self=*static_cast<FileJob*>(state);
        std::unique_lock lock(self.mutex);
        if (self.stop.requested()) return false;
        self.size=size;
        self.wake('s');
        self.decision.wait(lock,[&]{return self.approved || self.stop.requested();});
        return self.approved && !self.stop.requested();
    }
    void run() {
        tasks::cancellation=&stop;
        std::unique_lock lock(mutex);
        for (;;) {
            decision.wait(lock,[&]{return submitted || stop.requested();});
            if (stop.requested()) break;
            submitted=false;
            const std::string_view input(input_owner.get(),input_size);
            lock.unlock();
            if (writing) {
                files::Blocks payload{next.blocks.data(),next.blocks.size(),[](const void* src,size_t i) {
                    return static_cast<const std::string_view*>(src)[i];
                }};
                result.status=files::commit_blocks(input,payload,credits,next.expected,next.prefix,replacing);
            } else if (range) {
                result=files::read_at(input,range->offset,range->count,UINT64_MAX,UINT64_MAX,credits,{this,permit});
            } else {
                result=files::read(input,UINT64_MAX,UINT64_MAX,credits,false,{this,permit});
            }
            lock.lock();
            complete=true;
            wake('d');
        }
        tasks::cancellation=nullptr;
    }
    bool submit(std::string_view input,WriteSource source,Commit* commit,bool replace,uint64_t cost,const ReadRange* slice) {
        std::lock_guard lock(mutex);
        if (source.retain) {
            input_owner=source.retain(source.state);
            if (!input_owner) return false;
        } else {
            auto copy=std::make_shared<const std::string>(input);
            input_owner={copy,copy->data()};
        }
        input_size=input.size();
        range=slice?std::optional<ReadRange>(*slice):std::nullopt;
        delivered=false;
        if (commit) next=std::move(*commit);
        credits=cost;
        replacing=replace;
        approved=writing=commit!=nullptr;
        complete=false;
        submitted=true;
        decision.notify_one();
        return true;
    }
    bool start(ReadyQueue& ready) {
#ifndef _WIN32
        if (!detail::wake_pipe(receive.fd,notify.fd)) return false;
        // Zero is reserved for this reactor's file wake. Peer ids start at one.
        if (!ready.listen(receive.fd,0)) return false;
#endif
        try {
            worker=std::thread([this] {run();});
        } catch (const std::system_error&) {
            ready.forget(0);
            return false;
        }
        return true;
    }
    // nullopt resumes network waiting while the authorized read runs.
    std::optional<Reply> progress(ReadBudget budget) {
#ifdef _WIN32
        char phase=pending.exchange(0);
#else
        char phase;
        ssize_t got;
        do { got=::read(receive.fd,&phase,1); } while (got<0 && errno==EINTR);
        if (got!=1) return Reply{2};
#endif
        if (phase=='s') {
            std::lock_guard lock(mutex);
            if (size>budget.maximum) return Reply{16,SYNTREL_FILE_TOO_LARGE};
            if (size>*budget.remaining) return Reply{17};
            try {
                reservation=budget.reserve(budget.state,std::max<uint64_t>(1,size));
            } catch (const std::bad_alloc&) {
                return Reply{18};
            }
            if (!reservation) return Reply{18};
            if (*budget.remaining!=UINT64_MAX) *budget.remaining-=size;
            credits=size;
            approved=true;
            decision.notify_one();
            return std::nullopt;
        }
        std::lock_guard lock(mutex);
        if (!complete) return Reply{2};
        delivered=true;
        refund(budget.remaining);
        next={};
        input_owner.reset();
        reservation.reset();
        if (result.status==SYNTREL_FILE_MEMORY) return Reply{18};
        if (result.status==SYNTREL_FILE_BUDGET) return Reply{17};
        if (writing && (result.status==SYNTREL_FILE_OK || result.status==SYNTREL_FILE_SIZE_CHANGED))
            return Reply{19,result.status==SYNTREL_FILE_OK};
        if (result.status!=SYNTREL_FILE_OK) return Reply{16,static_cast<std::uint64_t>(result.status)};
        return Reply{15,0,std::move(result.bytes)};
    }
};
#ifdef _WIN32
// Shared inherited listeners are a POSIX launcher feature.
struct ListenerGroup {
    static constexpr unsigned workers=1;
    bool defer(uint64_t) { return false; }
    void accepted() {}
    void released(uint64_t) {}
};
#else
static int inherited_fd(const char* value) {
    if (!value) return -1;
    const auto* end=value+std::strlen(value);
    int fd=-1;
    auto parsed=std::from_chars(value,end,fd);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || fd<3 || fcntl(fd,F_GETFD)!=0) return -1;
    return fd;
}

// Keep small batches on fewer event loops without letting the busiest
// worker grow arbitrarily far ahead. This is a yield point, not a limit.
constexpr uint64_t accept_threshold(uint64_t total,uint64_t workers) {
    auto mean=total/workers;
    if (workers<=4) return mean+8;
    // Before the eight-peer cushion, stay within half the group and
    // four average shares. At high counts allow at most 48 extra peers.
    auto extra=std::min<uint64_t>({3*mean,total/2-mean,48});
    return mean+8+extra;
}
static_assert(accept_threshold(0,8)==8 && accept_threshold(7,8)==8);
static_assert(accept_threshold(128,5)==72 && accept_threshold(128,2)==72 && accept_threshold(128,4)==40);
static_assert(accept_threshold(32,8)==24 && accept_threshold(128,8)==72);
static_assert(accept_threshold(512,8)==120 && accept_threshold(128,32)==24);

// A launcher may pass a shared count with an inherited listener. This is
// advisory: no lock on the request path and no dependency on another process
// making progress. Only connection establishment and teardown update it.
struct ListenerGroup {
    static constexpr size_t bytes=3*sizeof(uint64_t);
    // A process-local fallback lock cannot protect this shared mapping.
    static constexpr bool supported=__atomic_always_lock_free(sizeof(uint64_t),nullptr);
    ListenerGroup()=default;
    ListenerGroup(const ListenerGroup&)=delete;
    ListenerGroup& operator=(const ListenerGroup&)=delete;
    uint64_t* words=nullptr;
    uint64_t workers=0;
    bool yielded=false;

    bool attach() {
        const char* setting=std::getenv("SYNTREL_LISTEN_GROUP_FD");
        if (!setting) return true;
        if constexpr (!supported) return false;
        int fd=inherited_fd(setting);
        if (fd<0) return false;
        struct stat st{};
        if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_nlink!=0 || st.st_uid!=geteuid() ||
            st.st_size!=bytes || (st.st_mode&0077)) return false;
        uint64_t header[2];
        if (pread(fd,header,sizeof(header),0)!=sizeof(header) ||
            header[0]!=UINT64_C(0x53594e4752503031) || header[1]<2 || header[1]>INT_MAX) return false;
        auto* mapping=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        if (mapping==MAP_FAILED) return false;
        ::close(fd);
        words=static_cast<uint64_t*>(mapping);
        workers=header[1];
        return true;
    }
    bool defer(uint64_t local) {
        if constexpr (!supported) return false;
        if (!words) return false;
        // Yield at most once per attempt, even if a sibling is paused.
        if (yielded) { yielded=false; return false; }
        auto total=__atomic_load_n(words+2,__ATOMIC_RELAXED);
        yielded=local>accept_threshold(total,workers);
        return yielded;
    }
    void accepted() {
        if constexpr (supported) if (words) __atomic_fetch_add(words+2,1,__ATOMIC_RELAXED);
    }
    void released(uint64_t count) {
        if constexpr (supported) if (words) __atomic_fetch_sub(words+2,count,__ATOMIC_RELAXED);
    }
    ~ListenerGroup() { if (words) munmap(words,bytes); }
};
#endif

struct Reactor {
    ListenerGroup group;
    ~Reactor() { group.released(active); }
    std::unique_ptr<FileJob> file, idle;
    std::string path;
    FileMark observed;
    Clock::time_point probe{};
    void remember(FileMark value) {
        observed=value;
        probe=Clock::now()+std::chrono::milliseconds(250);
    }
    // Retained payload length, including the prefix of a partial write.
    uint64_t queued=0;
    uint64_t active=0,connection_limit=0;
    bool accepting=true;
    int cancel_fd=-1; // Borrowed from the current task group.
    ReadyQueue ready;
    // One deferred first attempt covers the usual read -> reply -> wait loop.
    // Concurrent extra writes go through the normal writable queue, without
    // allocating another queue or limiting the number of active peers.
    uint64_t first_write=0;
    bool prefer_ready=false;
    // A listener has one fixed timeout. With a monotonic clock every
    // new or refreshed deadline goes last, including ties.
    using Timers=std::list<std::pair<Clock::time_point,uint64_t>>;
    Timers timers;
    Clock::time_point retry=Clock::time_point::max();
};
struct Socket:Descriptor {
#ifdef SYNTREL_TCP_TIMING
    timing::Sample sample;
#endif
    bool listener;
    uint64_t owner=0;
    std::unique_ptr<Reactor> reactor;
    std::chrono::milliseconds timeout{};
    Reactor::Timers::iterator timer{};
    Clock::time_point deadline=Clock::time_point::max();
    using Output=std::variant<std::shared_ptr<const char>,NativeBuffers::Pin>;
    Output output;
    const char* prefix() const {
        if (auto* pin=std::get_if<NativeBuffers::Pin>(&output))
            return reinterpret_cast<const char*>(syntrel_blob_data(pin->get()));
        return std::get<0>(output).get();
    }
    // output owns both immutable spans through one lifetime and charge.
    std::string_view tail;
    size_t length=0, written=0;
    // The epoll read watch for this socket can use TCP_INQ.
    bool edge_read=false;
    // Once draining, writes cannot extend the final protocol exchange.
    bool draining=false;
    bool sending=false, finish=false, notify_sent=true, paused=false, detached=false;
    Socket(NativeSocket fd,bool listener):Descriptor(fd),listener(listener) {}
    bool resume_read(Reactor& r,uint64_t id) {
        if (detached && !r.ready.listen(fd,id,true,edge_read)) return false;
        detached=false;
        paused=false;
        return true;
    }
    void release_write(Reactor& r) {
        if (!sending) return;
        r.queued-=length;
        sending=false;
        tail={};
        output.emplace<0>();
    }
    void arm(Socket& server,uint64_t id) {
        if (draining || !server.timeout.count()) return;
        auto& timers=server.reactor->timers;
        auto next=Clock::now()+server.timeout;
        if (deadline==Clock::time_point::max()) {
            timer=timers.emplace(timers.end(),next,id);
        } else {
            timer->first=next;
            timers.splice(timers.end(),timers,timer);
        }
        deadline=next;
    }
};

#ifdef _WIN32
Socket connect_ipv4(uint32_t address,uint16_t port,uint32_t timeout,int) {
    Socket s(open_socket(),false);
    if (!connect_ipv4_socket(s.fd,address,port,timeout)) return Socket(invalid_socket,false);
    return s;
}
Socket accept_client(NativeSocket fd,bool async) {
    Socket s(::accept(fd,nullptr,nullptr),false);
    if (s.fd==invalid_socket) socket_result(SOCKET_ERROR);
    else if (!SetHandleInformation(reinterpret_cast<HANDLE>(s.fd),HANDLE_FLAG_INHERIT,0) ||
             (async && (!nonblocking(s.fd) || !no_delay(s.fd)))) {
        close_socket(std::exchange(s.fd,invalid_socket));
        errno=EIO;
    }
    return s;
}
#else
bool nonblocking(int fd) {
    int flags=fcntl(fd,F_GETFL);
    return flags>=0 && fcntl(fd,F_SETFL,flags|O_NONBLOCK)>=0;
}

Socket connect_ipv4(uint32_t address,uint16_t port,uint32_t timeout,int cancel_fd) {
    auto failed=[] { return Socket(-1,false); };
#ifdef __linux__
    Socket s(::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0),false);
#else
    Socket s(::socket(AF_INET,SOCK_STREAM,0),false);
    if (s.fd>=0 && fcntl(s.fd,F_SETFD,FD_CLOEXEC)<0) return failed();
#endif
    if (!port || s.fd<0 || !nonblocking(s.fd)) return failed();
    int yes=1;
#ifdef SO_NOSIGPIPE
    if (setsockopt(s.fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes))<0) return failed();
#endif
    if (setsockopt(s.fd,IPPROTO_TCP,TCP_NODELAY,&yes,sizeof(yes))<0) return failed();
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_port=htons(port);
    addr.sin_addr.s_addr=htonl(address);
    if (::connect(s.fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))==0) return s;
    if (errno!=EINPROGRESS) return failed();
    auto until=Clock::now()+std::chrono::milliseconds(timeout);
    pollfd pending[]={{s.fd,POLLOUT,0},{cancel_fd,POLLIN,0}};
    for (;;) {
        auto left=std::chrono::ceil<std::chrono::milliseconds>(until-Clock::now()).count();
        if (tasks::cancelled()) return failed();
        int cap=tasks::start && cancel_fd<0?50:INT_MAX;
        int n=::poll(pending,cancel_fd>=0?2:1,static_cast<int>(std::clamp<decltype(left)>(left,0,cap)));
        if (n>0 && pending[1].revents) return failed();
        if (n>0) break;
        if ((n<0 && errno!=EINTR) || Clock::now()>=until) return failed();
    }
    int error=0;
    socklen_t len=sizeof(error);
    if (getsockopt(s.fd,SOL_SOCKET,SO_ERROR,&error,&len)<0 || error) return failed();
    return s;
}

Socket accept_client(int fd,bool async) {
#ifdef __APPLE__
    // On Darwin accept can dequeue and reset a client before reporting EMFILE.
    // Probe for an available slot before touching the listener queue.
    if (async) {
        Descriptor slot(fcntl(fd,F_DUPFD_CLOEXEC,0));
        if (slot.fd<0) return Socket(-1,false);
    }
#endif
    int client;
    do {
#ifdef __linux__
        client=::accept4(fd,nullptr,nullptr,SOCK_CLOEXEC|(async?SOCK_NONBLOCK:0));
#else
        client=::accept(fd,nullptr,nullptr);
#endif
    } while (client<0 && errno==EINTR);
    Socket s(client,false);
    if (client<0) return s;
#ifndef __linux__
    if (fcntl(client,F_SETFD,FD_CLOEXEC)<0 || (async && !nonblocking(client))) return Socket(-1,false);
#endif
#ifdef SO_NOSIGPIPE
    int yes=1;
    if (setsockopt(client,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes))<0) {
        // Darwin can return EINVAL for a peer reset while it was queued.
        // Only classify it as a disconnect when the socket confirms it.
        int failure=errno,pending=0;
        socklen_t length=sizeof(pending);
        if (getsockopt(client,SOL_SOCKET,SO_ERROR,&pending,&length)==0 &&
            (pending==ECONNRESET || pending==ECONNABORTED)) failure=pending;
        ::close(std::exchange(s.fd,-1));
        errno=failure;
        return s;
    }
#endif
    return s;
}
#endif
}
// Separate from data-file commit locks. Keep the same sidecar inode
// across replacements, and never unlink it on unlock.
struct ExclusiveLock {
#ifdef _WIN32
    files::win::Handle file;
    bool acquire(std::string_view path) {
        auto name=files::win::local_path(path);
        files::win::PrivateFile security;
        if (name.empty() || !security.prepare()) return false;
        file.value=CreateFileW(name.c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,
            &security.attributes,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        if (file.value==INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.value,&info) ||
            info.nNumberOfLinks!=1 || (info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)))
            return false;
        OVERLAPPED range{};
        return LockFileEx(file.value,LOCKFILE_EXCLUSIVE_LOCK|LOCKFILE_FAIL_IMMEDIATELY,0,
                          MAXDWORD,MAXDWORD,&range)!=0;
    }
#else
    int fd=-1;
    ~ExclusiveLock() {
        if (fd>=0) {
            if (held) ::flock(fd,LOCK_UN);
            ::close(fd);
        }
    }
    bool held=false;
    bool acquire(std::string_view path) {
        if (path.empty() || path.find('\0')!=path.npos) return false;
        fd=::open(std::string(path).c_str(),O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0600);
        struct stat st{};
        if (fd<0 || ::fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_nlink!=1) return false;
        held=::flock(fd,LOCK_EX|LOCK_NB)==0;
        return held;
    }
#endif
};
struct Registry {
    std::map<uint64_t,std::unique_ptr<ExclusiveLock>> locks;
    uint64_t next_lock=1;
    using Sockets=std::map<uint64_t,Socket>;
    Sockets sockets;
    // The usual read -> queue response -> wait path alternates between
    // the same two IDs. Insertions preserve map iterators. Clear both
    // before erasing anything, including a listener's entire peer set.
    Sockets::iterator listener=sockets.end(),client=sockets.end();
    Sockets::iterator find(uint64_t id) {
        if (client!=sockets.end() && client->first==id) return client;
        if (listener!=sockets.end() && listener->first==id) return listener;
        auto it=sockets.find(id);
        if (it!=sockets.end()) (it->second.listener?listener:client)=it;
        return it;
    }
    void erase(Sockets::iterator it) {
        listener=client=sockets.end();
        if (it->second.listener)
            std::erase_if(sockets,[id=it->first](const auto& pair){return pair.second.owner==id;});
        sockets.erase(it);
    }
    uint64_t next=1;
    // One scratch buffer per execution, shared by blocking and reactor reads.
    // Small replies own just their prefix. Large replies take the allocation.
    std::string input;
    std::ptrdiff_t receive(NativeSocket fd) {
        input.resize(16384);
#ifdef __APPLE__
        // TCP needs neither a source address nor message flags. Use the
        // stream read path on Darwin for blocking and reactor sockets.
        return ::read(fd,input.data(),input.size());
#elif defined(_WIN32)
        return socket_result(::recv(fd,input.data(),static_cast<int>(input.size()),0));
#else
        return ::recv(fd,input.data(),input.size(),0);
#endif
    }
    std::ptrdiff_t receive_peer(const Socket& peer,[[maybe_unused]] bool& revisit) {
#if defined(__linux__) && defined(TCP_INQ) && !defined(SYNTREL_TCP_POLL)
        if (peer.edge_read) {
            // Deliver at most one chunk per turn. TCP_INQ tells us whether
            // another read is needed without a speculative recv(EAGAIN).
            input.resize(16384);
            iovec part{input.data(),input.size()};
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
            msghdr msg{};
            msg.msg_iov=&part;
            msg.msg_iovlen=1;
            msg.msg_control=control;
            msg.msg_controllen=sizeof(control);
            auto n=::recvmsg(peer.fd,&msg,0);
            if (n>0) {
                int pending=-1;
                for (auto* c=CMSG_FIRSTHDR(&msg);c;c=CMSG_NXTHDR(&msg,c)) {
                    if (c->cmsg_level==IPPROTO_TCP && c->cmsg_type==TCP_INQ &&
                        c->cmsg_len>=CMSG_LEN(sizeof(pending))) {
                        std::memcpy(&pending,CMSG_DATA(c),sizeof(pending));
                        break;
                    }
                }
                revisit=revisit || pending!=0 || (msg.msg_flags&MSG_CTRUNC);
            }
            return n;
        }
#endif
        return receive(peer.fd);
    }
    std::string received(size_t n,NativeBuffers* native) {
        if (native && n<input.size()/2) {
            // Copy directly into the final owned Bytes before reusing input.
            native->received=syntrel_blob_from_bytes(native->context,
                reinterpret_cast<const uint8_t*>(input.data()),n,0);
            return {};
        }
        if (n<input.size()/2) return std::string(input.data(),n);
        input.resize(n);
        return std::move(input);
    }
    Reply insert(Socket&& socket) {
        // Peer values may cross a task boundary, but their sockets never do.
        // Keep task IDs disjoint across siblings, earlier groups and the parent.
        constexpr auto task_base=uint64_t{1}<<63;
        uint64_t token;
        if (tasks::start) {
            static std::atomic<uint64_t> last{UINT64_MAX};
            token=last.load(std::memory_order_relaxed);
            do {
                if (token<task_base) return {2};
            } while (!last.compare_exchange_weak(token,token-1,std::memory_order_relaxed));
        } else {
            if (next>=task_base) return {2};
            token=next++;
        }
        sockets.emplace(token,std::move(socket));
        return {0,token};
    }
    Reply attach(Socket& server,uint64_t owner,Socket peer) {
        auto& r=*server.reactor;
        peer.owner=owner;
        auto added=insert(std::move(peer));
        if (added.status) return added;
        auto inserted=find(added.value);
        auto& accepted=inserted->second;
#if defined(__linux__) && defined(TCP_INQ) && !defined(SYNTREL_TCP_POLL)
        // Keep outgoing clients, listeners and pipes level-triggered. Older
        // kernels can decline TCP_INQ without affecting the stream API.
        if (server.fd!=invalid_socket) {
            int yes=1;
            accepted.edge_read=::setsockopt(accepted.fd,IPPROTO_TCP,TCP_INQ,&yes,sizeof(yes))==0;
        }
#endif
        if (!r.ready.listen(accepted.fd,added.value,true,accepted.edge_read)) {
            erase(inserted);
            return {2};
        }
        ++r.active;
        r.group.accepted();
        accepted.arm(server,added.value);
        return added;
    }
    Reply drop(Reactor& r,uint64_t id,uint64_t reason=12) {
        auto it=find(id);
        if (it->second.deadline!=Clock::time_point::max())
            r.timers.erase(it->second.timer);
        if (r.first_write==id) r.first_write=0;
        it->second.release_write(r);
        r.ready.forget(id);
        erase(it);
        --r.active;
        r.group.released(1);
        return {reason,id};
    }
    Reply wait(uint64_t owner,Socket& server,NativeBuffers* native,bool watch=false,
               Clock::time_point until=Clock::time_point::max(),ReadBudget budget={}) {
        auto& r=*server.reactor;
        if (r.file && !budget.remaining) return {5};
        if (server.fd==invalid_socket && !r.active && !r.file) return {4};
        if (watch && r.path.empty()) return {2};
        bool attempted=false;
        // A shared nonblocking listener may have more peers queued. Keep
        // this budget local to one wait and recheck all deadlines and limits
        // on every pass, including retries after a successful accept.
        constexpr unsigned accept_batch=4;
        unsigned accepts_left=0;
        for (;;) {
            auto now=Clock::now();
            if (r.retry<=now) r.retry=Clock::time_point::max();
            const bool accept=server.fd!=invalid_socket && r.retry==Clock::time_point::max() &&
                              (!r.connection_limit || r.active<r.connection_limit);
            if (accept!=r.accepting) {
                if (!r.ready.listen(server.fd,owner,accept)) return {2};
                r.accepting=accept;
            }
            auto limit=std::min(r.retry,until);
            if (watch) {
                if (now>=r.probe) {
                    auto current=mark(r.path);
                    bool changed=current!=r.observed;
                    r.remember(current);
                    if (changed) return {14};
                }
                limit=std::min(limit,r.probe);
            }
            if (!r.timers.empty()) {
                auto [deadline,id]=*r.timers.begin();
                if (now>=deadline) return drop(r,id,13);
                limit=std::min(limit,deadline);
            }
            if (attempted && now>=until) return {14};
            attempted=true;
            int ms=-1;
            if (limit!=Clock::time_point::max()) {
                auto delay=std::chrono::ceil<std::chrono::milliseconds>(limit-now).count();
                ms=static_cast<int>(std::clamp<decltype(delay)>(delay,0,INT_MAX));
            }
            uint64_t id=r.first_write;
            bool revisit=false,from_queue=false;
            // Consume the budget before the attempt. A failed accept,
            // a deferral or a queued write ends the batch immediately.
            const unsigned remaining=accept && !id?accepts_left:0;
            accepts_left=0;
            if (remaining) {
                if (tasks::start && tasks::cancelled()) return {2};
                id=owner;
            } else if (!id || r.prefer_ready) {
                // A chain of writes submitted from Sent must yield to other
                // ready peers, the listener and file jobs. Never block with work pending.
                if (tasks::start) {
                    if (tasks::cancelled()) return {2};
                    if (r.cancel_fd<0 && (ms<0 || ms>50)) ms=50;
                }
#ifdef _WIN32
                // Winsock cannot wait on worker notifications or cancellation.
                if ((r.file || tasks::start) && (ms<0 || ms>10)) ms=10;
                int result;
                if (r.file && r.file->pending.load()) { id=0; result=1; }
                else result=r.ready.next(id?0:ms,id,revisit);
#else
                int result=r.ready.next(id?0:ms,id,revisit);
#endif
                from_queue=result>0;
                if (result<0) return {2};
                if (!result) {
                    if (!r.first_write) continue;
                    id=r.first_write;
                }
            }
            // A queued read for this peer can also trigger its first write.
            // Restore a consumed read edge after the write completes.
            const bool first=id && id==r.first_write;
            if (first) r.first_write=0;
            r.prefer_ready=first;
            if (!id && r.cancel_fd>=0) return {2};
            if (!id && r.file) {
                auto reply=r.file->progress(budget);
                if (!reply) continue;
                if (r.file->delivered) {
                    r.idle=std::move(r.file);
                } else {
                    r.ready.forget(0);
                    r.file.reset();
                }
                return std::move(*reply);
            }
            // A timer may have retired an id still present in this batch.
            auto it=find(id);
            if (it==sockets.end()) continue;
            auto& s=it->second;
            if (Clock::now()>=s.deadline) return drop(r,id,13);
            if (id==owner) {
                // A previous batch may still contain listener readiness.
                if (!r.accepting) continue;
                if (r.group.defer(r.active)) {
                    r.retry=Clock::now()+std::chrono::milliseconds(1);
                    continue;
                }
                auto peer=accept_client(server.fd,true);
                if (peer.fd==invalid_socket) {
                    if (errno==EAGAIN || errno==EWOULDBLOCK || errno==ECONNABORTED || errno==ECONNRESET) continue;
                    // A pending connection keeps the listener readable even
                    // when no descriptor is available. Service existing peers.
                    if (errno==EMFILE || errno==ENFILE || errno==ENOBUFS || errno==ENOMEM) {
                        r.retry=Clock::now()+std::chrono::milliseconds(50);
                        continue;
                    }
                    return {2};
                }
                auto added=attach(server,owner,std::move(peer));
                if (added.status) return added;
                if (r.group.workers>4)
                    accepts_left=remaining?remaining-1:accept_batch-1;
                continue;
            }
            if (s.sending) {
#ifdef SYNTREL_TCP_TIMING
                s.sample.begin_write();
#endif
                if (s.written<s.length) {
                    const auto split=s.length-s.tail.size();
                    std::ptrdiff_t n;
#ifdef _WIN32
                    // Preserve both pinned spans across short writes.
                    if (s.written<split) n=send_bytes(s.fd,s.prefix()+s.written,split-s.written);
                    else n=send_bytes(s.fd,s.tail.data()+(s.written-split),s.length-s.written);
#else
                    if (s.written>=split) {
                        n=::send(s.fd,s.tail.data()+(s.written-split),s.length-s.written,send_flags);
                    } else if (s.tail.empty()) {
                        n=::send(s.fd,s.prefix()+s.written,s.length-s.written,send_flags);
                    } else {
                        iovec parts[]={{const_cast<char*>(s.prefix()+s.written),split-s.written},
                                       {const_cast<char*>(s.tail.data()),s.tail.size()}};
                        msghdr message{};
                        message.msg_iov=parts;
                        message.msg_iovlen=2;
                        n=::sendmsg(s.fd,&message,send_flags);
                    }
#endif
                    if (n>0) s.written+=static_cast<size_t>(n);
                    else if (!n || (errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR)) return drop(r,id);
                    if (s.written<s.length) {
                        if (first && !r.ready.writing(s.fd,id,true)) return drop(r,id);
                        continue;
                    }
                }
#ifdef SYNTREL_TCP_TIMING
                s.sample.finish();
#endif
                if (s.finish) return drop(r,id);
                s.release_write(r);
                if ((!first || (from_queue && s.edge_read)) &&
                    !r.ready.writing(s.fd,id,false,s.edge_read)) return drop(r,id);
                s.arm(server,id);
                // Request/response peers can resume directly on their next read.
                if (!s.notify_sent) continue;
                return {11,id};
            }
            if (s.paused) {
                // Most clients wait for the reply. Remove the kernel watch
                // only when pipelined input or EOF would keep waking us.
                if (!s.detached && !r.ready.listen(s.fd,id,false)) return drop(r,id);
                s.detached=true;
                continue;
            }
            auto n=receive_peer(s,revisit);
            if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) continue;
            if (s.edge_read && ((n>0 && revisit) || (n<0 && errno==EINTR))) {
                // MOD rechecks readiness, including EOF after the last bytes.
                if (!r.ready.writing(s.fd,id,false,true)) return drop(r,id);
                if (n<0) continue;
            }
            if (n<0 && errno==EINTR) continue;
            if (n<=0) return drop(r,id);
#ifdef SYNTREL_TCP_TIMING
            s.sample.batch=r.ready.collected;
            s.sample.read=Clock::now();
#endif
            return {10,id,received(static_cast<size_t>(n),native)};
        }
    }
};

#ifndef _WIN32
// Socket activation is explicit on both sides. The launcher owns the bind
// and opts in by passing an inheritable descriptor. Never change O_NONBLOCK:
// that flag is shared by all processes using this open file description.
static int take_local_listener() {
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    const char* value=std::getenv("SYNTREL_LISTEN_FD");
    int fd=inherited_fd(value);
    if (fd<0) return -1;
    int flags=fcntl(fd,F_GETFL);
    if (flags<0 || !(flags&O_NONBLOCK)) return -1;
    int type=0;
    socklen_t size=sizeof(type);
    if (getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&size)<0 || type!=SOCK_STREAM) return -1;
#ifdef __APPLE__
    // Darwin defines SO_ACCEPTCONN but getsockopt can return ENOPROTOOPT.
    socket_fdinfo info{};
    if (proc_pidfdinfo(getpid(),fd,PROC_PIDFDSOCKETINFO,&info,sizeof(info))!=sizeof(info) ||
        info.psi.soi_kind!=SOCKINFO_TCP || info.psi.soi_proto.pri_tcp.tcpsi_state!=TSI_S_LISTEN) return -1;
#else
    int listening=0;
    size=sizeof(listening);
    if (getsockopt(fd,SOL_SOCKET,SO_ACCEPTCONN,&listening,&size)<0 || !listening) return -1;
#endif
    sockaddr_in local{};
    size=sizeof(local);
    if (getsockname(fd,reinterpret_cast<sockaddr*>(&local),&size)<0 || size!=sizeof(local) ||
        local.sin_family!=AF_INET || local.sin_addr.s_addr!=htonl(INADDR_LOOPBACK)) return -1;
    return fcntl(fd,F_SETFD,FD_CLOEXEC)==0?fd:-1;
}
#endif
#endif

#if defined(__unix__) || defined(__APPLE__) || defined(_WIN32)
// Do not change permissions of existing directories. Reject a link at the leaf.
static Reply create_private_directory(std::string_view path) {
    if (path.empty() || path.find('\0')!=path.npos) return {2};
#ifdef _WIN32
    auto full=files::win::local_path(path,true);
    files::win::PrivateFile security;
    if (full.empty() || !security.prepare()) return {2};
    if (CreateDirectoryW(full.c_str(),&security.attributes)) return {0,1};
    if (GetLastError()!=ERROR_ALREADY_EXISTS) return {2};
    DWORD flags=GetFileAttributesW(full.c_str());
    if (flags==INVALID_FILE_ATTRIBUTES || !(flags&FILE_ATTRIBUTE_DIRECTORY) ||
        (flags&FILE_ATTRIBUTE_REPARSE_POINT)) return {2};
#else
    std::string name(path);
    while (name.size()>1 && name.back()=='/') name.pop_back();
    if (::mkdir(name.c_str(),0700)==0) return {0,1};
    struct stat st{};
    if (errno!=EEXIST || ::lstat(name.c_str(),&st)!=0 || !S_ISDIR(st.st_mode)) return {2};
#endif
    return {0,0};
}

// One bounded line directly from a terminal. No fallback to redirected input.
// Allocate before changing console state, and restore on every return path.
static Reply hidden_line() {
    constexpr size_t limit=65536;
    std::string result;
    result.reserve(limit);
#ifdef _WIN32
    HANDLE input=GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode=0;
    std::wstring line;
    line.reserve(limit);
    if (!GetConsoleMode(input,&mode) ||
        !SetConsoleMode(input,mode&~(ENABLE_ECHO_INPUT|ENABLE_LINE_INPUT|ENABLE_PROCESSED_INPUT)))
        return {2};
    bool complete=false;
    for (;;) {
        INPUT_RECORD event{};
        DWORD count=0;
        if (!ReadConsoleInputW(input,&event,1,&count) || !count) break;
        if (event.EventType!=KEY_EVENT || !event.Event.KeyEvent.bKeyDown) continue;
        const auto& key=event.Event.KeyEvent;
        wchar_t ch=key.uChar.UnicodeChar;
        if (ch==3 || ch==4 || key.wVirtualKeyCode==VK_ESCAPE) break;
        if (ch==L'\r' || ch==L'\n') {complete=true;break;}
        if (ch==L'\b') {
            for (unsigned i=0;i<key.wRepeatCount && !line.empty();++i) {
                bool low=line.back()>=0xdc00 && line.back()<=0xdfff;
                line.pop_back();
                if (low && !line.empty() && line.back()>=0xd800 && line.back()<=0xdbff)
                    line.pop_back();
            }
        } else if (ch>=32) {
            if (key.wRepeatCount>limit-line.size()) break;
            line.append(key.wRepeatCount,ch);
        }
    }
    if (!SetConsoleMode(input,mode) || !complete) return {2};
    if (!line.empty()) {
        result.resize(limit);
        int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,line.data(),
            static_cast<int>(line.size()),result.data(),static_cast<int>(limit),nullptr,nullptr);
        if (!n) return {2};
        result.resize(n);
    }
#else
    termios previous{};
    if (::tcgetattr(STDIN_FILENO,&previous)) return {2};
    auto raw=previous;
    raw.c_lflag&=~(ECHO|ECHONL|ICANON|ISIG|IEXTEN);
    raw.c_cc[VMIN]=1;
    raw.c_cc[VTIME]=0;
    if (::tcsetattr(STDIN_FILENO,TCSAFLUSH,&raw)) return {2};
    bool complete=false;
    for (;;) {
        unsigned char ch=0;
        if (::read(STDIN_FILENO,&ch,1)!=1) break;
        if (ch==3 || ch==4 || ch==27) break;
        if (ch=='\r' || ch=='\n') {complete=true;break;}
        if (ch==8 || ch==127) {
            while (!result.empty() && (result.back()&0xc0)==0x80) result.pop_back();
            if (!result.empty()) result.pop_back();
        } else if (ch>=32) {
            if (result.size()==limit) break;
            result.push_back(static_cast<char>(ch));
        }
    }
    int restored;
    do {restored=::tcsetattr(STDIN_FILENO,TCSAFLUSH,&previous);} while (restored && errno==EINTR);
    if (restored || !complete) return {2};
#endif
    return {0,0,std::move(result)};
}

// Read one name without enumerating the process environment. A successful
// lookup uses value=1 even when the variable contains an empty string.
static Reply environment_value(std::string_view name) {
    if (name.empty() || name.size()>32767 || name.find('\0')!=name.npos ||
        name.find('=')!=name.npos) return {2};
#ifdef _WIN32
    std::wstring key(name.size(),L'\0');
    int units=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,name.data(),
        static_cast<int>(name.size()),key.data(),static_cast<int>(key.size()));
    if (!units) return {2};
    key.resize(units);
    std::wstring value(32768,L'\0');
    SetLastError(ERROR_SUCCESS);
    DWORD n=GetEnvironmentVariableW(key.c_str(),value.data(),static_cast<DWORD>(value.size()));
    if (!n) {
        DWORD error=GetLastError();
        if (error==ERROR_ENVVAR_NOT_FOUND) return {0,0};
        if (error==ERROR_SUCCESS) return {0,1};
        return {2};
    }
    if (n>=value.size()) return {2};
    std::string result(n*4,'\0');
    int size=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,value.data(),
        static_cast<int>(n),result.data(),static_cast<int>(result.size()),nullptr,nullptr);
    if (!size) return {2};
    result.resize(size);
    return {0,1,std::move(result)};
#else
    const char* value=std::getenv(std::string(name).c_str());
    if (!value) return {0,0};
    if (std::strlen(value)>1048576) return {2};
    return {0,1,value};
#endif
}

// Resolve the existing directory itself. A displayed path is not a
// capability and must not be used as a substitute for access checks.
static Reply directory_path(std::string_view path) {
    if (path.empty() || path.find('\0')!=path.npos) return {2};
#ifdef _WIN32
    auto full=files::win::local_path(path,true);
    if (full.empty()) return {2};
    files::win::Handle dir;
    dir.value=CreateFileW(full.c_str(),FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,nullptr);
    BY_HANDLE_FILE_INFORMATION info{};
    if (dir.value==INVALID_HANDLE_VALUE || !GetFileInformationByHandle(dir.value,&info) ||
        !(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)) return {2};
    DWORD size=GetFinalPathNameByHandleW(dir.value,nullptr,0,FILE_NAME_NORMALIZED);
    if (!size || size>32768) return {2};
    std::wstring name(size,L'\0');
    DWORD n=GetFinalPathNameByHandleW(dir.value,name.data(),size,FILE_NAME_NORMALIZED);
    if (n<7 || n>=size || !name.starts_with(L"\\\\?\\") || name[5]!=L':' || name[6]!=L'\\') return {2};
    std::string result(n*4,'\0');
    int bytes=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,name.data()+4,
        static_cast<int>(n-4),result.data(),static_cast<int>(result.size()),nullptr,nullptr);
    if (!bytes) return {2};
    result.resize(bytes);
    return {0,0,std::move(result)};
#else
    std::unique_ptr<char,decltype(&std::free)> full(::realpath(std::string(path).c_str(),nullptr),&std::free);
    struct stat st{};
    if (!full || ::stat(full.get(),&st)!=0 || !S_ISDIR(st.st_mode)) return {2};
    return {0,0,std::string(full.get())};
#endif
}

// Pin directories while opening descendants. Never check a link and
// then reopen its target by name. Read only through the validated handle.
static Reply read_beneath(std::string_view input,uint64_t limit,ReadBudget budget) {
    auto split=input.find('\0');
    if (!budget.remaining || !split || split==input.npos || input.size()>131072) return {2};
    auto root=input.substr(0,split),rel=input.substr(split+1);
    if (rel.empty() || rel.find('\0')!=rel.npos || rel.find_first_of("\\:")!=rel.npos) return {2};
    for (size_t pos=0;;) {
        auto end=rel.find('/',pos);
        auto part=rel.substr(pos,end-pos);
        if (part.empty() || part=="." || part==".." || part.back()==' ' || part.back()=='.') return {2};
        if (end==rel.npos) break;
        pos=end+1;
    }
    const auto joined=std::string(root)+(root.back()=='/'?"":"/")+std::string(rel);
#ifdef _WIN32
    if (root.size()<3 || root[1]!=':' || (root[2]!='\\' && root[2]!='/')) return {2};
    const auto path=files::win::local_path(joined);
    if (path.empty()) return {2};
    std::list<files::win::Handle> held;
    uint64_t size=0;
    for (size_t pos=3;;) {
        const auto end=path.find(L'\\',pos);
        bool last=end==path.npos;
        auto& handle=held.emplace_back();
        handle.value=CreateFileW(path.substr(0,end).c_str(),last?GENERIC_READ:FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        if (handle.value==INVALID_HANDLE_VALUE || GetFileType(handle.value)!=FILE_TYPE_DISK ||
            !GetFileInformationByHandle(handle.value,&info) || (info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) ||
            bool(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)==last) return {2};
        if (last) {
            size=(uint64_t(info.nFileSizeHigh)<<32)|info.nFileSizeLow;
            break;
        }
        pos=end+1;
    }
#else
    if (root.front()!='/') return {2};
    struct File { int fd; ~File(){if (fd>=0) ::close(fd);} } file{::open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC)};
    if (file.fd<0) return {2};
    for (size_t pos=1;;) {
        const auto end=joined.find('/',pos);
        const auto part=joined.substr(pos,end-pos);
        bool last=end==joined.npos;
        if (part.empty() || part=="." || part=="..") return {2};
        const int next=::openat(file.fd,part.c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC|(last?0:O_DIRECTORY));
        if (next<0) return {2};
        ::close(file.fd);
        file.fd=next;
        if (last) break;
        pos=end+1;
    }
    struct stat info{};
    if (::fstat(file.fd,&info)!=0 || !S_ISREG(info.st_mode) || info.st_size<0) return {2};
    uint64_t size=static_cast<uint64_t>(info.st_size);
#endif
    if (size>limit || size>budget.maximum || size>SIZE_MAX) return {2};
    if (size>*budget.remaining) return {17};
    if (*budget.remaining!=UINT64_MAX) *budget.remaining-=size;
    std::string data(static_cast<size_t>(size),'\0');
    size_t done=0;
    for (;;) {
        char extra=0;
        auto dest=done==size?&extra:data.data()+done;
        auto want=done==size?1:std::min<size_t>(data.size()-done,65536);
#ifdef _WIN32
        DWORD n=0;
        if (!ReadFile(held.back().value,dest,static_cast<DWORD>(want),&n,nullptr)) return {2};
#else
        auto n=::read(file.fd,dest,want);
        if (n<0 && errno==EINTR) continue;
        if (n<0) return {2};
#endif
        if (!n) break;
        if (done==size) return {2};
        done+=n;
    }
    if (done!=size) return {2};
    return {0,0,std::move(data)};
}

// A single layer, without opening children. Each record is a kind byte
// followed by a NUL-terminated name. Never return a partial directory.
static Reply directory_entries(std::string_view path) {
    if (path.empty() || path.find('\0')!=path.npos) return {2};
    std::string data;
    uint64_t count=0;
    auto add=[&](char kind,std::string_view name) {
        if (++count>65536 || data.size()+name.size()+2>4194304) return false;
        data.push_back(kind);
        data.append(name);
        data.push_back('\0');
        return true;
    };
#ifdef _WIN32
    auto full=files::win::local_path(path,true);
    if (full.empty()) return {2};
    files::win::Handle dir;
    dir.value=CreateFileW(full.c_str(),FILE_LIST_DIRECTORY|FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    BY_HANDLE_FILE_INFORMATION info{};
    if (dir.value==INVALID_HANDLE_VALUE || !GetFileInformationByHandle(dir.value,&info) ||
        !(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)) return {2};
    alignas(FILE_ID_BOTH_DIR_INFO) unsigned char page[16384];
    for (;;) {
        if (!GetFileInformationByHandleEx(dir.value,FileIdBothDirectoryInfo,page,sizeof page)) {
            if (GetLastError()==ERROR_NO_MORE_FILES) break;
            return {2};
        }
        size_t pos=0;
        for (;;) {
            auto* entry=reinterpret_cast<FILE_ID_BOTH_DIR_INFO*>(page+pos);
            constexpr auto header=offsetof(FILE_ID_BOTH_DIR_INFO,FileName);
            if (pos>sizeof page-header || entry->FileNameLength>sizeof page-pos-header ||
                entry->FileNameLength%sizeof(wchar_t)) return {2};
            std::wstring_view name(entry->FileName,entry->FileNameLength/sizeof(wchar_t));
            if (name!=L"." && name!=L"..") {
                char utf8[4096];
                int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,name.data(),
                    static_cast<int>(name.size()),utf8,sizeof utf8,nullptr,nullptr);
                auto flags=entry->FileAttributes;
                char kind=(flags&FILE_ATTRIBUTE_REPARSE_POINT)?'l':(flags&FILE_ATTRIBUTE_DIRECTORY)?'d':'f';
                if (!n || !add(kind,{utf8,static_cast<size_t>(n)})) return {2};
            }
            if (!entry->NextEntryOffset) break;
            if (entry->NextEntryOffset>=sizeof page-pos || entry->NextEntryOffset%alignof(FILE_ID_BOTH_DIR_INFO)) return {2};
            pos+=entry->NextEntryOffset;
        }
    }
#else
    int fd=::open(std::string(path).c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return {2};
    auto* raw=::fdopendir(fd);
    if (!raw) { ::close(fd); return {2}; }
    struct Close { void operator()(DIR* d) const { ::closedir(d); } };
    std::unique_ptr<DIR,Close> dir(raw);
    for (;;) {
        errno=0;
        auto* entry=::readdir(dir.get());
        if (!entry) {
            if (errno) return {2};
            break;
        }
        std::string_view name(entry->d_name);
        if (name=="." || name=="..") continue;
        struct stat st{};
        if (::fstatat(fd,entry->d_name,&st,AT_SYMLINK_NOFOLLOW)!=0) {
            if (errno==ENOENT) continue;
            return {2};
        }
        char kind=S_ISLNK(st.st_mode)?'l':S_ISDIR(st.st_mode)?'d':S_ISREG(st.st_mode)?'f':'o';
        if (!add(kind,name)) return {2};
    }
#endif
    return {0,count,std::move(data)};
}
#endif

// Only std.net and std.system generate these operations.
Reply exchange(Context& ctx,std::string_view bytes,uint64_t op,uint64_t token,WriteSource source,std::string_view tail,ReadBudget budget,Commit* commit) {
    if (tasks::start) {
        // A task owns a fresh registry. Only client creation, client I/O,
        // interval clocks and group start may run inside it.
        if (op!=28 && op!=5 && op!=7 && op!=8 && op!=27 && op!=30 && op!=33 && op!=34 &&
            op!=22 && op!=32 && (op&255)!=13 && (op&255)!=29 && (op&255)!=31) return {1};
        if (tasks::cancelled() && op!=5 && op!=30) return {2};
    }
    if (op==30) {
        auto ticks=std::chrono::steady_clock::now().time_since_epoch();
        return {0,static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ticks).count())};
    }
#if defined(__unix__) || defined(__APPLE__) || defined(_WIN32)
    if (op==49) return read_beneath(bytes,token,budget);
    if (op==42) return directory_entries(bytes);
    if (op==43) return directory_path(bytes);
    if (op==44) return environment_value(bytes);
    if (op==45) return create_private_directory(bytes);
    if (op==46) return hidden_line();
    if (op==47) {
        if (!ctx) ctx=std::make_shared<Registry>();
        if (ctx->locks.size()>=256 || !ctx->next_lock) return {2};
        auto lock=std::make_unique<ExclusiveLock>();
        if (!lock->acquire(bytes)) return {2};
        auto id=ctx->next_lock++;
        ctx->locks.emplace(id,std::move(lock));
        return {0,id};
    }
    if (op==48) {
        if (!ctx || !ctx->locks.erase(token)) return {2};
        return {0};
    }
    if (op==40) {
        auto now=std::chrono::system_clock::now().time_since_epoch();
        auto millis=std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
        if (millis<0) return {2};
        return {0,static_cast<uint64_t>(millis)};
    }
    if (op==41) {
#ifdef _WIN32
        DWORD mode{};
        bool terminal=GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE),&mode)!=0;
#else
        bool terminal=::isatty(STDIN_FILENO)==1;
#endif
        return {0,terminal?1u:0u};
    }
    // Bounded retry delay, outside scoped tasks and without a busy loop.
    if (op==39) {
        if (token>60000) return {2};
        std::this_thread::sleep_for(std::chrono::milliseconds(token));
        return {0};
    }
    // Fresh OS entropy for protocol challenges. Never fall back to a PRNG.
    if (op==38) {
        std::string random(32,'\0');
#ifdef _WIN32
        if (BCryptGenRandom(nullptr,reinterpret_cast<PUCHAR>(random.data()),32,
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG)!=0) return {2};
#else
        int fd=::open("/dev/urandom",O_RDONLY|O_CLOEXEC);
        if (fd<0) return {2};
        size_t pos=0;
        while (pos<random.size()) {
            auto n=::read(fd,random.data()+pos,random.size()-pos);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) break;
            pos+=static_cast<size_t>(n);
        }
        ::close(fd);
        if (pos!=random.size()) return {2};
#endif
        return {0,0,std::move(random)};
    }
    // Address-bearing operations are distinct from the existing local API.
    uint32_t address=INADDR_LOOPBACK;
    if (op==36 || (op&255)==37) {
        if (bytes.size()!=4) return {2};
        address=0;
        for (unsigned char octet:bytes) address=(address<<8)|octet;
        if (!(address>>24) || (address>>24)>=224) return {2};
        op-=op==36?30:8;
    }
    if (op==33 || op==34) {
#ifdef _WIN32
        return cpu_time(op==33);
#elif defined(CLOCK_THREAD_CPUTIME_ID) && defined(CLOCK_PROCESS_CPUTIME_ID)
        timespec ts{};
        if (clock_gettime(op==33?CLOCK_THREAD_CPUTIME_ID:CLOCK_PROCESS_CPUTIME_ID,&ts))
            return {errno==EINVAL || errno==ENOSYS?1u:2u};
        constexpr uint64_t scale=1000000000;
        if (ts.tv_sec<0 || static_cast<uint64_t>(ts.tv_sec)>(UINT64_MAX-ts.tv_nsec)/scale) return {2};
        return {0,static_cast<uint64_t>(ts.tv_sec)*scale+static_cast<uint64_t>(ts.tv_nsec)};
#else
        return {1};
#endif
    }
#ifdef _WIN32
    if (!winsock()) return {1};
#endif
    if ((op==25)!=(budget.range!=nullptr)) return {2};
    if ((op==20 || op==23)!=(commit!=nullptr) || (commit && !source.retain)) return {2};
    if (op==28) {
        Socket s(invalid_socket,true);
        s.timeout=std::chrono::milliseconds(token);
        s.reactor=std::make_unique<Reactor>();
        s.reactor->accepting=false;
#ifndef _WIN32
        if (tasks::start) {
            // Task clients never run file jobs, so zero is free for their wake.
            int fd=tasks::start->cancel_fd();
            if (fd>=0 && s.reactor->ready.listen(fd,0)) s.reactor->cancel_fd=fd;
        }
#endif
        if (!ctx) ctx=std::make_shared<Registry>();
        return ctx->insert(std::move(s));
    }
    if (op==26) {
#ifdef _WIN32
        return {1};
#else
        Socket s(take_local_listener(),true);
        if (s.fd==invalid_socket) return {2};
        s.timeout=std::chrono::milliseconds(token);
        if (!ctx) ctx=std::make_shared<Registry>();
        s.reactor=std::make_unique<Reactor>();
        if (!s.reactor->group.attach() || !s.reactor->ready.listen(s.fd,ctx->next)) return {2};
        return ctx->insert(std::move(s));
#endif
    }
    if (op==0 || op==6) {
        const auto timeout=op==6?token>>16:0;
        if (op==6) token&=65535;
        if (token>65535) return {2};
#ifdef _WIN32
        Socket s(open_socket(),true);
        const int exclusive=1;
        if (s.fd==invalid_socket || setsockopt(s.fd,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,
                reinterpret_cast<const char*>(&exclusive),sizeof(exclusive))<0) return {2};
#elif defined(__linux__)
        Socket s(::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0),true);
#else
        Socket s(::socket(AF_INET,SOCK_STREAM,0),true);
        if (s.fd!=invalid_socket && fcntl(s.fd,F_SETFD,FD_CLOEXEC)<0) return {2};
#endif
        if (s.fd==invalid_socket) return {2};
        if (op==6) {
            if (!nonblocking(s.fd)) return {2};
#ifndef _WIN32
            // A replacement may bind after stop_accepting while accepted
            // connections still drain. Never share a live listening socket.
            int reuse=1;
            if (::setsockopt(s.fd,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse))<0) return {2};
#endif
            s.timeout=std::chrono::milliseconds(timeout);
        }
        sockaddr_in addr{};
        addr.sin_family=AF_INET;
        addr.sin_port=htons(static_cast<uint16_t>(token));
        addr.sin_addr.s_addr=htonl(address);
        if (::bind(s.fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))<0) {
#ifdef _WIN32
            auto error=WSAGetLastError();
            return {error==WSAEADDRINUSE || error==WSAEACCES?3u:2u};
#else
            return {errno==EADDRINUSE?3u:2u};
#endif
        }
        if (::listen(s.fd,SOMAXCONN)<0) return {2};
        if (!ctx) ctx=std::make_shared<Registry>();
        if (op==6) {
            s.reactor=std::make_unique<Reactor>();
            if (!s.reactor->ready.listen(s.fd,ctx->next)) return {2};
        }
        return ctx->insert(std::move(s));
    }
    if (!ctx) return {4};
    auto it=ctx->find(token);
    if (it==ctx->sockets.end()) return {4};
    const NativeSocket fd=it->second.fd;
    if (op==5) {
        if (it->second.owner) {
            auto owner=ctx->find(it->second.owner);
            if (owner==ctx->sockets.end()) return {4};
            ctx->drop(*owner->second.reactor,token);
            return {0};
        }
        if (auto& reactor=it->second.reactor; reactor && reactor->file)
            reactor->file->finish(budget.remaining);
        ctx->erase(it);
        return {0};
    }
    if (it->second.listener) {
        if (op==1) {
            if (fd==invalid_socket) return {4};
            sockaddr_in addr{};
            socklen_t len=sizeof(addr);
            if (::getsockname(fd,reinterpret_cast<sockaddr*>(&addr),&len)<0) return {2};
            return {0,ntohs(addr.sin_port)};
        }
        if (it->second.reactor) {
            auto& r=*it->second.reactor;
            if ((op&255)==31 && fd==invalid_socket && (op>>8)<=UINT32_MAX && tasks::start) {
                auto tick=tasks::start->arrive(op>>8);
                if (!tick) return {2};
                return {0,*tick};
            }
            if ((op&255)==29 && fd==invalid_socket && (op>>24)<=UINT32_MAX) {
                auto peer=connect_ipv4(address,static_cast<uint16_t>(op>>8),op>>24,r.cancel_fd);
                if (peer.fd==invalid_socket) return {2};
                return ctx->attach(it->second,token,std::move(peer));
            }
            if (op==7) return ctx->wait(token,it->second,source.native);
            if (op==14) return {0,r.queued};
            if (op==17) return {0,r.active};
            if (op==19) {
                if (fd!=invalid_socket) {
                    r.ready.forget(token);
                    r.accepting=false;
                    r.retry=Clock::time_point::max();
                    close_socket(std::exchange(it->second.fd,invalid_socket));
                }
                return {0};
            }
            if ((op&255)==18 && (op>>8)<=UINT32_MAX) {
                if (fd==invalid_socket) return {4};
                r.connection_limit=op>>8;
                return {0};
            }
            if (op==15 || op==16 || op==20 || op==21 || op==23 || op==24 || op==25) {
                if (!budget.remaining || (!commit && !budget.reserve)) return {1};
                if (op==15 || op==25 || commit) {
                    if (r.file) return {5};
                    uint64_t cost=UINT64_MAX;
                    if (commit) {
                        cost=commit->prefix.size();
                        if (cost>*budget.remaining) return {17};
                        for (auto part:commit->blocks) {
                            if (part.size()>*budget.remaining-cost) return {17};
                            cost+=part.size();
                        }
                    }
                    if (!r.idle) {
                        auto job=std::make_unique<FileJob>();
                        if (!job->start(r.ready)) return {2};
                        r.idle=std::move(job);
                    }
                    if (!r.idle->submit(bytes,source,commit,op==23,*budget.remaining==UINT64_MAX?UINT64_MAX:cost,budget.range)) return {2};
                    if (commit && *budget.remaining!=UINT64_MAX) *budget.remaining-=cost;
                    r.file=std::move(r.idle);
                    return {0};
                }
                if (!r.file) return {2};
                if (r.file->writing!=(op!=16) || r.file->replacing!=(op==24)) return {5};
                return ctx->wait(token,it->second,source.native,false,Clock::time_point::max(),budget);
            }
            if (op==10) {
                if (bytes.empty() || bytes.find('\0')!=std::string_view::npos) return {2};
                r.path.assign(bytes);
                r.remember(mark(r.path));
                return {0};
            }
            if (op==11) return ctx->wait(token,it->second,source.native,true);
            if (op==12) {
                if (r.path.empty()) return {2};
                return {0,mark(r.path)!=r.observed};
            }
            // Upper bits carry a UInt[32] duration, including zero for polling.
            if ((op&255)==13 && (op>>8)<=UINT32_MAX)
                return ctx->wait(token,it->second,source.native,false,Clock::now()+std::chrono::milliseconds(op>>8));
        }
        if (op!=2 || fd==invalid_socket) return {4};
        auto client=accept_client(fd,false);
        if (client.fd==invalid_socket) return {2};
        return ctx->insert(std::move(client));
    }
    if (it->second.owner) {
        auto& peer=it->second;
        if (op==22) {
            if (peer.sending) return {5};
            peer.paused=true;
            return {0};
        }
        if (op!=8 && op!=9 && op!=27 && op!=32 && op!=35) return {4};
        if (peer.sending) return {5};
        auto owner=ctx->find(peer.owner);
        if (owner==ctx->sockets.end()) return {4};
        auto& server=owner->second;
        if (op==35) {
            if (!server.timeout.count()) return {1};
            peer.arm(server,token);
            peer.draining=true;
            return {0};
        }
        if (op==32) return {peer.resume_read(*server.reactor,token)?0u:2u};
        if (tail.size()>SIZE_MAX-bytes.size()) return {2};
        const auto length=bytes.size()+tail.size();
        if (length>UINT64_MAX-server.reactor->queued) return {2};
        Socket::Output output;
        if (source.native) {
            auto pin=source.native->pin();
            if (!pin) return {2};
            output=std::move(pin);
        } else if (source.retain) {
            auto owner=source.retain(source.state);
            if (!owner) return {2};
            output=std::move(owner);
        } else {
            // Standalone runtime callers may only have a temporary string_view.
            auto copy=std::make_shared<std::string>(bytes);
            copy->append(tail);
            tail={};
            output=std::shared_ptr<const char>(copy,copy->data());
        }
        auto& r=*server.reactor;
        if (peer.paused && !peer.resume_read(r,token)) return {2};
        if (!r.first_write) r.first_write=token;
        else if (!r.ready.writing(fd,token,true)) {
            ctx->drop(r,token);
            return {2};
        }
        peer.output=std::move(output);
        peer.tail=tail;
        peer.length=length;
        server.reactor->queued+=peer.length;
        peer.written=0;
        peer.sending=true;
        peer.finish=op==9;
        peer.notify_sent=op!=27;
        peer.arm(server,token);
        return {0};
    }
    if (op==3) {
        std::ptrdiff_t n;
        do { n=ctx->receive(fd); } while (n<0 && errno==EINTR);
        if (n<0) return {2};
        return {0,0,ctx->received(static_cast<size_t>(n),source.native)};
    }
    if (op==4) {
        while (!bytes.empty()) {
            auto n=send_bytes(fd,bytes.data(),bytes.size());
            if (n<0 && errno==EINTR) continue;
            if (n<=0) return {2};
            bytes.remove_prefix(static_cast<size_t>(n));
        }
        return {0};
    }
    return {4};
#else
    return {};
#endif
}
}

static syntrel_blob* tcp_call(syntrel_blob_context* c,syntrel_blob* data,syntrel_blob* tail,
    uint64_t op,uint64_t token,uint64_t* status,uint64_t* value,uint64_t* remaining,const lang::tcp::ReadRange* range=nullptr) {
    lang::tcp::Reply reply;
    try {
        auto bytes=std::string_view(reinterpret_cast<const char*>(syntrel_blob_data(data)),syntrel_blob_byte_length(data));
        lang::tcp::NativeBuffers input{c,data,tail};
        std::string_view suffix;
        if (tail) suffix={reinterpret_cast<const char*>(syntrel_blob_data(tail)),static_cast<size_t>(syntrel_blob_byte_length(tail))};
        auto reserve=[](void* state,uint64_t size) -> std::shared_ptr<void> {
            auto* account=static_cast<syntrel_payload_account*>(state);
            if (size>account->limit-account->live) return {};
            account->live+=size;
            account->peak=std::max(account->peak,account->live);
            return {account,[size](syntrel_payload_account* owner){owner->live-=size;}};
        };
        auto* domain=syntrel_blob_domain(c);
        lang::tcp::ReadBudget read{domain->value_limit,remaining,domain->account,reserve,range};
        reply=lang::tcp::exchange(lang::detail::sockets(c),bytes,op,token,{&input,lang::tcp::NativeBuffers::retain,&input},suffix,read);
        if (reply.status==17) return lang::detail::fail_blob(c,SYNTREL_FILE_IO_LIMIT);
        if (reply.status==18) return lang::detail::fail_blob(c,SYNTREL_BLOB_MEMORY);
        // Leave the failed transfer's status intact for checked_blob.
        if (input.failed) return nullptr;
        if (input.received) {
            *status=reply.status;
            *value=reply.value;
            return *input.received;
        }
    } catch (const std::bad_alloc&) { reply.status=2; }
    *status=reply.status;
    *value=reply.value;
    return lang::detail::adopt_blob(c,std::move(reply.bytes));
}

extern "C" syntrel_blob* syntrel_tcp_range(syntrel_blob_context* c,syntrel_blob* path,
    uint64_t op,uint64_t token,uint64_t offset,uint64_t count,uint64_t* status,uint64_t* value,uint64_t* remaining) {
    const lang::tcp::ReadRange range{offset,count};
    return tcp_call(c,path,nullptr,op,token,status,value,remaining,&range);
}
extern "C" syntrel_blob* syntrel_tcp_io(syntrel_blob_context* c,syntrel_blob* data,
    uint64_t op,uint64_t token,uint64_t* status,uint64_t* value,uint64_t* remaining) {
    return tcp_call(c,data,nullptr,op,token,status,value,remaining);
}
extern "C" syntrel_blob* syntrel_tcp_pair(syntrel_blob_context* c,syntrel_blob* data,syntrel_blob* tail,
    uint64_t op,uint64_t token,uint64_t* status,uint64_t* value) {
    return tcp_call(c,data,tail,op,token,status,value,nullptr);
}
extern "C" syntrel_blob* syntrel_tcp_exchange(syntrel_blob_context* c,syntrel_blob* data,
    uint64_t op,uint64_t token,uint64_t* status,uint64_t* value) {
    return syntrel_tcp_pair(c,data,nullptr,op,token,status,value);
}

extern "C" syntrel_blob* syntrel_tcp_blocks(syntrel_blob_context* c,syntrel_blob* path,
    uint64_t op,uint64_t token,uint64_t expected,syntrel_blob* prefix,const uint8_t* slots,uint64_t count,
    uint64_t* status,uint64_t* value,uint64_t* remaining) {
    lang::tcp::Reply reply{2};
    try {
        struct Input {
            syntrel_blob_context* context;
            std::vector<syntrel_blob*> blobs;
            bool failed=false;
        } input{c,{path,prefix}};
        auto view=[](syntrel_blob* blob) {
            return std::string_view(reinterpret_cast<const char*>(syntrel_blob_data(blob)),syntrel_blob_byte_length(blob));
        };
        if ((count && !slots) || count>SIZE_MAX/sizeof(std::string_view)-2)
            return lang::detail::fail_blob(c,SYNTREL_BLOB_MEMORY);
        lang::tcp::Commit commit{expected,view(prefix),{}};
        commit.blocks.reserve(count);
        input.blobs.resize(count+2);
        if (count) std::memcpy(input.blobs.data()+2,slots,count*sizeof(path));
        for (size_t i=0;i<count;++i) commit.blocks.push_back(view(input.blobs[i+2]));
        auto pin=[](void* state)->std::shared_ptr<const char> {
            auto& in=*static_cast<Input*>(state);
            if (syntrel_blob_transfer(in.context,in.blobs.data(),in.blobs.size(),nullptr,0)!=0) {
                in.failed=true;
                return {};
            }
            auto* name=reinterpret_cast<const char*>(syntrel_blob_data(in.blobs.front()));
            return {name,[ctx=in.context,refs=std::move(in.blobs)](const char*) {
                syntrel_blob_transfer(ctx,nullptr,0,refs.data(),refs.size());
            }};
        };
        reply=lang::tcp::exchange(lang::detail::sockets(c),view(path),op,token,{&input,pin},{},
                                  {0,remaining,nullptr,nullptr},&commit);
        if (input.failed) return nullptr;
        if (reply.status==17) return lang::detail::fail_blob(c,SYNTREL_FILE_IO_LIMIT);
    } catch (const std::bad_alloc&) {
        return lang::detail::fail_blob(c,SYNTREL_BLOB_MEMORY);
    } catch (const std::length_error&) {
        return lang::detail::fail_blob(c,SYNTREL_BLOB_MEMORY);
    }
    *status=reply.status;
    *value=reply.value;
    return lang::detail::adopt_blob(c,{});
}
