/* Only linked into the second AOT test executable via --wrap=fsync. */
#include <errno.h>
#include <unistd.h>

int __wrap_fsync(int fd) {
    /* Fail only after all 128 KiB have been written. */
    errno = lseek(fd, 0, SEEK_CUR) == 128 * 1024 ? ENOSPC : EIO;
    return -1;
}
