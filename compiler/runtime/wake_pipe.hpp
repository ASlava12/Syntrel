#pragma once
#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>

namespace lang::detail {
// Publish both descriptors together. Leave closed standard streams closed.
inline bool wake_pipe(int& reader,int& writer) {
    int fds[2];
#ifdef __linux__
    if (::pipe2(fds,O_CLOEXEC)<0) return false;
#else
    if (::pipe(fds)<0) return false;
#endif
    for (int& fd:fds) {
        if (fd<=STDERR_FILENO) {
            int copy=::fcntl(fd,F_DUPFD_CLOEXEC,3);
            if (copy<0) goto fail;
            ::close(fd);
            fd=copy;
        }
#ifndef __linux__
        else if (::fcntl(fd,F_SETFD,FD_CLOEXEC)<0) goto fail;
#endif
    }
    reader=fds[0];
    writer=fds[1];
    return true;
fail:
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
}
}
#endif
