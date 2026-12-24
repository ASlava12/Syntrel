#include "../runtime/file_writer.hpp"
#include "lang/process_deadline.hpp"
#include <cerrno>
#include <cstring>
#include <unistd.h>

namespace {
enum class Fault { Full, Quota, Io, Zero, Stall, Short, Pause };
Fault fault{};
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
    if (sync_calls==1) {errno=EINTR;return -1;}
    // Synchronize only after the entire payload has reached the temporary file.
    if (::lseek(fd,0,SEEK_CUR)!=9) ::_exit(7);
    if (stall_sync) wait_for_deadline();
    if (sync_error) {errno=sync_error;return -1;}
    return ::fsync(fd);
}
ssize_t partial_write(int fd,const void* bytes,std::size_t length) {
    ++calls;
    if (calls==1) return ::write(fd,bytes,3);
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
    if (sync_error) return result==(sync_error==EIO?NEW_LANG_FILE_IO_FAILURE:NEW_LANG_FILE_NO_SPACE)?0:4;
    if (fault==Fault::Pause) {
        switch (result) {
        case NEW_LANG_FILE_OK: return 0;
        case NEW_LANG_FILE_PUBLISHED_CLEANUP_ERROR: return 40;
        case NEW_LANG_FILE_IO_FAILURE: return 41;
        case NEW_LANG_FILE_NO_SPACE: return 42;
        default: return 6;
        }
    }
    auto expected=fault==Fault::Short?NEW_LANG_FILE_OK:
        fault==Fault::Quota || fault==Fault::Full?NEW_LANG_FILE_NO_SPACE:NEW_LANG_FILE_IO_FAILURE;
    return result==expected?0:4;
}
