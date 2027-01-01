#include "../runtime/file_writer.hpp"
#include "../runtime/task_cancellation.hpp"
#include "lang/process_deadline.hpp"
#include <cerrno>
#include <cstring>
#include <unistd.h>

namespace {
enum class Fault { Full, Quota, Io, Zero, Stall, Short, Pause };
Fault fault{};
lang::tasks::Cancellation stop;
bool cancel_write{},cancel_sync{},cancel_retry{};
int calls{},sync_calls{};
int sync_error{};
bool stall_sync{};
[[noreturn]] void wait_for_deadline() {
    lang::process_host::ProcessDeadline deadline;
    deadline.start(50);
    for (;;) ::pause();
}
int flush(int fd) {
    ++sync_calls;
    if (sync_calls==1) {
        if (cancel_retry) stop.request();
        errno=EINTR;
        return -1;
    }
    // Synchronize only after the entire payload has reached the temporary file.
    if (::lseek(fd,0,SEEK_CUR)!=9) ::_exit(7);
    if (stall_sync) wait_for_deadline();
    if (sync_error) {errno=sync_error;return -1;}
    auto result=::fsync(fd);
    if (cancel_sync) stop.request();
    return result;
}
ssize_t partial_write(int fd,const void* bytes,std::size_t length) {
    ++calls;
    if (calls==1) {
        auto n=::write(fd,bytes,3);
        if (cancel_write && n==3) stop.request();
        return n;
    }
    if (calls==2) {errno=EINTR;return -1;}
    if (fault==Fault::Pause) {
        char command{};
        if (::write(STDOUT_FILENO,"!",1)!=1 || ::read(STDIN_FILENO,&command,1)!=1) ::_exit(5);
        if (command=='e') {errno=ENOSPC;return -1;}
        if (command=='d') fault=Fault::Stall;
    }
    if (fault==Fault::Full) {errno=ENOSPC;return -1;}
    if (fault==Fault::Quota) {errno=EDQUOT;return -1;}
    if (fault==Fault::Io) {errno=EIO;return -1;}
    if (fault==Fault::Zero) return 0;
    if (fault==Fault::Stall) wait_for_deadline();
    return ::write(fd,bytes,length);
}
}
int main(int argc,char** argv) {
    if (argc!=3) return 2;
    if (!std::strncmp(argv[1],"cancel-",7)) {
        fault=Fault::Short;
        lang::tasks::cancellation=&stop;
        cancel_write=!std::strcmp(argv[1],"cancel-write");
        cancel_sync=!std::strcmp(argv[1],"cancel-sync");
        cancel_retry=!std::strcmp(argv[1],"cancel-retry");
        bool before=!std::strcmp(argv[1],"cancel-before");
        if (before) stop.request();
        uint64_t remaining=9;
        auto result=lang::files::detail::write_using(argv[2],std::string_view("new\0bytes",9),
                                                    remaining,partial_write,flush);
        lang::tasks::cancellation=nullptr;
        if (result!=SYNTREL_FILE_UNAVAILABLE || remaining!=(before?9u:0u)) return 8;
        if (calls!=(before?0:cancel_write?1:3) || sync_calls!=(cancel_retry?1:cancel_sync?2:0)) return 9;
        return 0;
    }
    bool sync=!std::strncmp(argv[1],"sync-",5);
    if (sync) {
        fault=Fault::Short;
        if (!std::strcmp(argv[1],"sync-full")) sync_error=ENOSPC;
        else if (!std::strcmp(argv[1],"sync-quota")) sync_error=EDQUOT;
        else if (!std::strcmp(argv[1],"sync-io")) sync_error=EIO;
        else if (!std::strcmp(argv[1],"sync-stall")) stall_sync=true;
        else if (std::strcmp(argv[1],"sync-ok")) return 2;
    } else if (!std::strcmp(argv[1],"stall")) fault=Fault::Stall;
    else if (!std::strcmp(argv[1],"pause")) fault=Fault::Pause;
    else if (!std::strcmp(argv[1],"quota")) fault=Fault::Quota;
    else if (!std::strcmp(argv[1],"io")) fault=Fault::Io;
    else if (!std::strcmp(argv[1],"zero")) fault=Fault::Zero;
    else if (!std::strcmp(argv[1],"short")) fault=Fault::Short;
    else if (std::strcmp(argv[1],"full")) return 2;
    uint64_t remaining=9;
    auto result=lang::files::detail::write_using(argv[2],std::string_view("new\0bytes",9),remaining,partial_write,
        sync?flush:nullptr);
    if (calls!=3 || remaining || sync_calls!=(sync?2:0)) return 3;
    if (sync_error) return result==(sync_error==EIO?SYNTREL_FILE_IO_FAILURE:SYNTREL_FILE_NO_SPACE)?0:4;
    if (fault==Fault::Pause) {
        switch (result) {
        case SYNTREL_FILE_OK: return 0;
        case SYNTREL_FILE_PUBLISHED_CLEANUP_ERROR: return 40;
        case SYNTREL_FILE_IO_FAILURE: return 41;
        case SYNTREL_FILE_NO_SPACE: return 42;
        default: return 6;
        }
    }
    auto expected=fault==Fault::Short?SYNTREL_FILE_OK:
        fault==Fault::Quota || fault==Fault::Full?SYNTREL_FILE_NO_SPACE:SYNTREL_FILE_IO_FAILURE;
    return result==expected?0:4;
}
