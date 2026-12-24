#pragma once
#include "lang/process_host.hpp"
#include <chrono>
#include <climits>
#include <iostream>
#ifndef _WIN32
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#endif

namespace lang::process_host {
// Only the process launchers install this policy. Embedded sinks keep their
// callback contract. Never toggle O_NONBLOCK on a shared open file description.
class ProcessOutput final : private std::streambuf {
    uint32_t timeout_{};
    std::streambuf* previous_{};
    static int32_t write(void* user,uint32_t stream,const uint8_t* data,uint64_t size,uint64_t* written) {
        *written=0;
#ifndef _WIN32
        if (stream!=NEW_LANG_CONSOLE_STDOUT && stream!=NEW_LANG_CONSOLE_STDERR) return 1;
        const int fd=stream==NEW_LANG_CONSOLE_STDERR?STDERR_FILENO:STDOUT_FILENO;
        struct stat info{};
        while (::fstat(fd,&info)<0) if (errno!=EINTR) return 1;
        const bool socket=S_ISSOCK(info.st_mode);
        if (socket || S_ISFIFO(info.st_mode)) {
            uint64_t chunk=PIPE_BUF;
            if (socket) {
                int type=0;
                socklen_t len=sizeof(type);
                if (::getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&len)<0 || type!=SOCK_STREAM) return 1;
#ifdef __APPLE__
                // A Darwin local socket can block on a large send even with
                // MSG_DONTWAIT. Stay within the readiness low water mark.
                int low=0;
                len=sizeof(low);
                if (::getsockopt(fd,SOL_SOCKET,SO_SNDLOWAT,&low,&len)<0 || low<=0) return 1;
                chunk=std::min<int>(low,65536);
#else
                chunk=65536;
#endif
            }
            using namespace std::chrono;
            const auto deadline=steady_clock::now()+milliseconds(static_cast<ProcessOutput*>(user)->timeout_);
            while (*written<size) {
                auto left=ceil<milliseconds>(deadline-steady_clock::now()).count();
                if (left<=0) return 1;
                pollfd event{fd,POLLOUT,0};
                auto ready=::poll(&event,1,static_cast<int>(std::min<int64_t>(INT_MAX,left)));
                if (ready<0 && errno!=EINTR) return 1;
                if (ready<=0) continue;
                if (!(event.revents&POLLOUT) || (event.revents&(POLLHUP|POLLERR|POLLNVAL))) return 1;
                // Pipes require a single writer. A large blocking write could
                // wait for more space even after readiness was reported.
                auto n=socket?::send(fd,data+*written,std::min(size-*written,chunk),MSG_DONTWAIT):
                              ::write(fd,data+*written,std::min(size-*written,chunk));
                if (n>0) *written+=static_cast<uint64_t>(n);
                else if (n>=0 || (errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR)) return 1;
            }
            return 0;
        }
#endif
        return console_write(nullptr,stream,data,size,written);
    }
    // A diagnostic about a failed stderr write must not block on the same pipe.
    std::streamsize xsputn(const char* data,std::streamsize size) override {
        if (size<=0) return 0;
        uint64_t count=0;
        write(this,NEW_LANG_CONSOLE_STDERR,reinterpret_cast<const uint8_t*>(data),size,&count);
        return static_cast<std::streamsize>(count);
    }
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch,traits_type::eof())) return traits_type::not_eof(ch);
        const char byte=traits_type::to_char_type(ch);
        return xsputn(&byte,1)==1?ch:traits_type::eof();
    }
public:
    ProcessOutput()=default;
    ProcessOutput(const ProcessOutput&)=delete;
    ProcessOutput& operator=(const ProcessOutput&)=delete;
    void enable(uint32_t timeout) {
        if (!timeout || previous_) return;
        timeout_=timeout;
        previous_=std::cerr.rdbuf(this);
    }
    new_lang_console_sink sink() {
        return timeout_?new_lang_console_sink{this,&write}:new_lang_console_sink{nullptr,&console_write};
    }
    ~ProcessOutput() override {if (previous_) std::cerr.rdbuf(previous_);}
};
}
