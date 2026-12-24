#pragma once
#include "link_snapshot.hpp"
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace lang::detail {
struct LinkDescriptor {
    int fd{-1};
    LinkDescriptor()=default;
    LinkDescriptor(const LinkDescriptor&)=delete;
    ~LinkDescriptor() {if (fd>=0) ::close(fd);}
};

// Mach-O LLD opens the inherited write end through /dev/fd. Drain even
// oversized reports so that an unusable receipt never stalls publication.
class ReportPipe {
    LinkDescriptor reader_,writer_;
    std::string bytes_;
    std::size_t total_{};
    bool complete_{};
    std::jthread drain_;
    void receive(std::stop_token stop) {
        char buffer[8192];
        for (;;) {
            // After stop, perform a final read before deciding that a
            // lingering inherited writer prevents us from confirming EOF.
            const bool stopping=stop.stop_requested();
            auto n=::read(reader_.fd,buffer,sizeof buffer);
            if (n>0) {
                total_+=static_cast<std::size_t>(n);
                if (total_<=LinkSnapshot::limit) bytes_.append(buffer,static_cast<std::size_t>(n));
                continue;
            }
            if (!n) {complete_=true;return;}
            if (errno==EINTR) continue;
            if ((errno!=EAGAIN && errno!=EWOULDBLOCK) || stopping) return;
            pollfd pending{reader_.fd,POLLIN,0};
            if (::poll(&pending,1,50)<0 && errno!=EINTR) return;
        }
    }
public:
    bool open() {
        int ends[2];
        if (::pipe(ends)!=0) return false;
        reader_.fd=ends[0];
        writer_.fd=ends[1];
        if (::fcntl(reader_.fd,F_SETFD,FD_CLOEXEC)<0 || ::fcntl(reader_.fd,F_SETFL,O_NONBLOCK)<0)
            return false;
        bytes_.reserve(LinkSnapshot::limit);
        try {
            drain_=std::jthread([this](std::stop_token stop){receive(stop);});
        } catch (const std::system_error&) {return false;}
        return true;
    }
    std::string path() const {return "/dev/fd/"+std::to_string(writer_.fd);}
    void finish() {
        ::close(writer_.fd);
        writer_.fd=-1;
        drain_.request_stop();
        drain_.join();
    }
    std::optional<std::uint64_t> size() const {
        if (!complete_) return {};
        return total_;
    }
    std::string_view data() const {
        if (!complete_ || total_>LinkSnapshot::limit) return {};
        return bytes_;
    }
};
}
