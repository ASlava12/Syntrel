// Run only on an isolated Linux tmpfs prepared by cross_file_space.py.
#include "../runtime/file_writer.hpp"
#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <string>
#include <sys/statvfs.h>
#include <unistd.h>

namespace {
int descriptors() {
    auto* directory=::opendir("/proc/self/fd");
    if (!directory) return -1;
    int count=0;
    while (auto* entry=::readdir(directory))
        if (entry->d_name[0]!='.') ++count;
    ::closedir(directory);
    return count;
}
size_t written{};
int failure{};
ssize_t observe(int fd,const void* bytes,size_t size) {
    auto n=::write(fd,bytes,size);
    if (n>0) written+=n;
    if (n<0) failure=errno;
    return n;
}
}

int main() {
    struct statvfs volume{};
    if (::statvfs(".",&volume) || volume.f_blocks*volume.f_frsize!=256*1024 || volume.f_files!=12)
        return 2;
    const auto expected=volume.f_favail<2?0:volume.f_bavail*volume.f_frsize;
    const std::string payload(128*1024,'x');
    if (expected>=payload.size()) return 3;
    auto initial=descriptors();
    if (initial<0) return 4;
    for (unsigned attempt=0;attempt<64;++attempt) {
        uint64_t remaining=payload.size();
        written=0;
        failure=0;
        auto code=lang::files::detail::write_using("report",payload,remaining,observe,::fsync);
        if (code!=NEW_LANG_FILE_NO_SPACE || remaining || written!=expected ||
            failure!=(volume.f_favail<2?0:ENOSPC) || descriptors()!=initial) {
            std::fprintf(stderr,"attempt %u: status %d, bytes %zu, errno %d, remaining %llu, fds %d/%d\n",
                attempt,code,written,failure,static_cast<unsigned long long>(remaining),descriptors(),initial);
            return 5;
        }
    }
}
