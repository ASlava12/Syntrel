#pragma once
#include <array>
#include <cerrno>
#include <cstdint>
#ifdef _WIN32
#include <winsock2.h>
#include <map>
#include <vector>
#else
#include <fcntl.h>
#include <unistd.h>
#if defined(__APPLE__) && !defined(SYNTREL_TCP_POLL)
#include <sys/event.h>
#elif defined(__linux__) && !defined(SYNTREL_TCP_POLL)
#include <sys/epoll.h>
#else
#include <map>
#include <poll.h>
#include <vector>
#endif

#endif
namespace lang::tcp {
#ifdef _WIN32
using NativeSocket=SOCKET;
#else
using NativeSocket=int;
#endif
// One event queue per server. Never store pointers into the registry
// or identify a connection by its reusable file descriptor in a ready batch.
class ReadyQueue {
#if defined(__APPLE__) && !defined(SYNTREL_TCP_POLL)
    // Revisit kqueue more often under sustained load (ADR 684).
    static constexpr int capacity=32;
#else
    static constexpr int capacity=64;
#endif
    std::array<uint64_t,capacity> batch{};
    size_t index=0, count=0;
#if defined(__APPLE__) && !defined(SYNTREL_TCP_POLL)
    int queue=::kqueue();
    bool change(int fd,uint64_t id,bool add) {
        struct kevent64_s ev{};
        ev.ident=fd;
        ev.filter=EVFILT_READ;
        ev.flags=add?EV_ADD:EV_DELETE;
        ev.udata=id;
        return ::kevent64(queue,&ev,1,nullptr,0,0,nullptr)==0;
    }
    int collect(int ms) {
        struct kevent64_s events[capacity];
        timespec timeout{ms/1000,(ms%1000)*1000000L};
        int n=::kevent64(queue,nullptr,0,events,capacity,0,ms<0?nullptr:&timeout);
        for (int i=0;i<n;++i) {
            if (events[i].flags&EV_ERROR) { errno=EIO;return -1; }
            batch[i]=events[i].udata;
        }
        return n;
    }
#elif defined(__linux__) && !defined(SYNTREL_TCP_POLL)
    int queue=::epoll_create1(EPOLL_CLOEXEC);
    std::array<bool,capacity> terminal{};
    bool change(int fd,uint64_t id,int operation,bool write,bool edge) {
        epoll_event ev{};
        ev.events=write?EPOLLOUT:EPOLLIN;
        if (!write && edge) ev.events|=EPOLLET|EPOLLRDHUP;
        ev.data.u64=id;
        return ::epoll_ctl(queue,operation,fd,&ev)==0;
    }
    int collect(int ms) {
        epoll_event events[capacity];
        int n=::epoll_wait(queue,events,capacity,ms);
        for (int i=0;i<n;++i) {
            batch[i]=events[i].data.u64;
            terminal[i]=(events[i].events&(EPOLLERR|EPOLLHUP|EPOLLRDHUP))!=0;
        }
        return n;
    }
#else
    std::map<uint64_t,pollfd> watches;
    uint64_t cursor=0;
    int collect(int ms) {
        std::vector<pollfd> fds;
        std::vector<uint64_t> ids;
        auto append=[&](auto begin,auto end){
            for (auto i=begin;i!=end;++i) {
                fds.push_back(i->second);
                ids.push_back(i->first);
            }
        };
        auto start=watches.upper_bound(cursor);
        append(start,watches.end());
        append(watches.begin(),start);
#ifdef _WIN32
        // WSAPoll rejects an empty set (paused peers or a file-only wait).
        if (fds.empty()) {
            ::Sleep(ms<0?INFINITE:static_cast<DWORD>(ms));
            return 0;
        }
        if (fds.size()>ULONG_MAX) { errno=EINVAL; return -1; }
        int n=::WSAPoll(fds.data(),static_cast<ULONG>(fds.size()),ms);
        if (n<0) errno=WSAGetLastError()==WSAEINTR?EINTR:EIO;
#else
        int n=::poll(fds.data(),fds.size(),ms);
#endif
        if (n<=0) return n;
        size_t used=0;
        for (size_t i=0;i<fds.size() && used<batch.size();++i) if (fds[i].revents) {
            cursor=ids[i];
            batch[used++]=cursor;
        }
        return static_cast<int>(used);
    }
#endif
public:
#ifdef SYNTREL_TCP_TIMING
    timing::Clock::time_point collected;
#endif
    ReadyQueue() {
#if defined(__APPLE__) && !defined(SYNTREL_TCP_POLL)
        if (queue>=0 && fcntl(queue,F_SETFD,FD_CLOEXEC)<0) {
            ::close(queue);
            queue=-1;
        }
#endif
    }
    ReadyQueue(const ReadyQueue&)=delete;
    ~ReadyQueue() {
#if (defined(__APPLE__) || defined(__linux__)) && !defined(SYNTREL_TCP_POLL)
        if (queue>=0) ::close(queue);
#endif
    }
    bool listen(NativeSocket fd,uint64_t id,bool enable=true,[[maybe_unused]] bool edge=false) {
#if defined(__APPLE__) && !defined(SYNTREL_TCP_POLL)
        return change(fd,id,enable);
#elif defined(__linux__) && !defined(SYNTREL_TCP_POLL)
        return change(fd,id,enable?EPOLL_CTL_ADD:EPOLL_CTL_DEL,false,edge);
#else
        if (enable) watches[id]={fd,POLLIN,0};else watches.erase(id);
        return true;
#endif
    }
    bool writing(NativeSocket fd,uint64_t id,bool write,[[maybe_unused]] bool edge=false) {
#if defined(__APPLE__) && !defined(SYNTREL_TCP_POLL)
        struct kevent64_s changes[2]{};
        changes[0].ident=changes[1].ident=fd;
        changes[0].filter=write?EVFILT_READ:EVFILT_WRITE;
        changes[1].filter=write?EVFILT_WRITE:EVFILT_READ;
        changes[0].flags=EV_DELETE;
        changes[1].flags=EV_ADD;
        changes[1].udata=id;
        return ::kevent64(queue,changes,2,nullptr,0,0,nullptr)==0;
#elif defined(__linux__) && !defined(SYNTREL_TCP_POLL)
        return change(fd,id,EPOLL_CTL_MOD,write,edge);
#else
        watches[id]={fd,static_cast<short>(write?POLLOUT:POLLIN),0};
        return true;
#endif
    }
    void forget([[maybe_unused]] uint64_t id) {
        // Closing the only descriptor removes kernel registrations.
#if (!defined(__APPLE__) && !defined(__linux__)) || defined(SYNTREL_TCP_POLL)
        watches.erase(id);
#endif
    }
    // Zero means deadline or interruption. The caller recomputes time left.
    int next(int ms,uint64_t& id,[[maybe_unused]] bool& closing) {
        if (index==count) {
            int n=collect(ms);
            if (n<=0) return n<0 && errno!=EINTR?-1:0;
#ifdef SYNTREL_TCP_TIMING
            collected=timing::Clock::now();
#endif
            index=0;
            count=static_cast<size_t>(n);
        }
#if defined(__linux__) && !defined(SYNTREL_TCP_POLL)
        closing=terminal[index];
#endif
        id=batch[index++];
        return 1;
    }
};
}
