#pragma once
#include "files_windows.hpp"

namespace lang::tcp {
inline bool winsock() {
    struct Session {
        WSADATA data{};
        bool ok=WSAStartup(MAKEWORD(2,2),&data)==0;
        ~Session() { if (ok) WSACleanup(); }
    };
    static Session session;
    return session.ok;
}

inline SOCKET open_socket() {
    return WSASocketW(AF_INET,SOCK_STREAM,IPPROTO_TCP,nullptr,0,
                      WSA_FLAG_OVERLAPPED|WSA_FLAG_NO_HANDLE_INHERIT);
}

inline bool nonblocking(SOCKET fd) {
    u_long enabled=1;
    return ioctlsocket(fd,FIONBIO,&enabled)==0;
}

inline bool no_delay(SOCKET fd) {
    const int yes=1;
    return setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<const char*>(&yes),sizeof(yes))==0;
}

// Failed connects signal exceptfds. WSAPoll on older systems may miss them.
inline bool connect_ipv4_socket(SOCKET fd,uint32_t address,uint16_t port,uint32_t timeout) {
    if (!port || fd==INVALID_SOCKET || !nonblocking(fd) || !no_delay(fd)) return false;
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_port=htons(port);
    addr.sin_addr.s_addr=htonl(address);
    if (::connect(fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))==0) return true;
    if (WSAGetLastError()!=WSAEWOULDBLOCK) return false;
    using namespace std::chrono;
    auto until=steady_clock::now()+milliseconds(timeout);
    while (!tasks::cancelled()) {
        auto left=ceil<microseconds>(until-steady_clock::now()).count();
        left=std::clamp<decltype(left)>(left,0,tasks::start?10000:INT_MAX);
        timeval delay{static_cast<long>(left/1000000),static_cast<long>(left%1000000)};
        fd_set write{},fail{};
        FD_SET(fd,&write);
        FD_SET(fd,&fail);
        int n=::select(0,nullptr,&write,&fail,&delay);
        if (n>0) {
            int error=0,len=sizeof(error);
            return getsockopt(fd,SOL_SOCKET,SO_ERROR,reinterpret_cast<char*>(&error),&len)==0 &&
                   !error && !FD_ISSET(fd,&fail) && FD_ISSET(fd,&write);
        }
        if ((n<0 && WSAGetLastError()!=WSAEINTR) || steady_clock::now()>=until) break;
    }
    return false;
}

// Only errors with distinct retry behavior need translation.
inline int socket_result(int result) {
    if (result==SOCKET_ERROR) {
        switch (WSAGetLastError()) {
        case WSAEINTR: errno=EINTR; break;
        case WSAECONNABORTED: case WSAECONNRESET: errno=ECONNRESET; break;
        case WSAEWOULDBLOCK:
            errno=EAGAIN; break;
        case WSAEMFILE: case WSAENOBUFS: errno=ENOBUFS; break;
        default: errno=EIO;
        }
    }
    return result;
}

inline int send_bytes(SOCKET fd,const char* data,size_t n) {
    return socket_result(::send(fd,data,static_cast<int>(std::min<size_t>(n,INT_MAX)),0));
}

struct FileMark {
    DWORD volume{},high{},low{},size_high{},size_low{},time_high{},time_low{},error{};
    bool operator==(const FileMark&) const = default;
};
inline FileMark mark(const std::string& path) {
    files::win::Handle file;
    file.value=CreateFileW(files::win::local_path(path).c_str(),FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,nullptr);
    BY_HANDLE_FILE_INFORMATION info{};
    if (file.value==INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.value,&info)) {
        FileMark failed;
        failed.error=GetLastError();
        return failed;
    }
    return {info.dwVolumeSerialNumber,info.nFileIndexHigh,info.nFileIndexLow,
            info.nFileSizeHigh,info.nFileSizeLow,info.ftLastWriteTime.dwHighDateTime,
            info.ftLastWriteTime.dwLowDateTime};
}

inline Reply cpu_time(bool thread) {
    FILETIME created,exit,kernel,user;
    if (!(thread?GetThreadTimes(GetCurrentThread(),&created,&exit,&kernel,&user)
                :GetProcessTimes(GetCurrentProcess(),&created,&exit,&kernel,&user))) return {2};
    auto ticks=[](FILETIME t) { return (uint64_t{t.dwHighDateTime}<<32)|t.dwLowDateTime; };
    const auto k=ticks(kernel),u=ticks(user);
    if (k>UINT64_MAX/100 || u>UINT64_MAX/100-k) return {2};
    return {0,(k+u)*100};
}
}
