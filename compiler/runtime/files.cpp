#include "blob_storage.hpp"
#include "lang/files.hpp"
#include "task_cancellation.hpp"
#include "lang/utf8.hpp"
#include <algorithm>
#include <cstring>
#include <vector>
#include <new>
#include <stdexcept>
#ifdef _WIN32
#include "files_windows.hpp"
#endif

#if defined(__unix__) || defined(__APPLE__)
#include "file_writer.hpp"
#include "lang/process_deadline.hpp"
#include <cerrno>
#include <chrono>
#include <climits>
#include <poll.h>
#include <cstdio>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/uio.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/acl.h>
#include <sys/clonefile.h>
#include <sys/xattr.h>
#elif defined(__linux__)
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif
#endif

namespace lang::files {
// Each invocation (including a worker) owns a stack. Runtime teardown
// closes any readers left by a trap, even when normal cleanup cannot run.
struct Pending {
    std::string bytes;
    std::size_t pos{};
    std::string_view unread() const {return std::string_view(bytes).substr(pos);}
    void replace(std::string data) {bytes=std::move(data);pos=0;}
};
struct Reader {
    Pending file_buffer;
    uint64_t token{};
    uint32_t mode{};
    uint64_t size{},maximum{},delivered{};
    std::string partial; // up to three bytes of an unfinished UTF-8 scalar
    unsigned missing{};
    bool standard{},short_reads{},finished{};
    std::optional<uint32_t> timeout_ms;
    // Only the active stdin reader can own a scratch buffer. Never expose
    // uninitialized bytes or retain this allocation in a returned value.
    std::unique_ptr<char[]> scratch;
    std::size_t capacity{};
    syntrel_file_status status{SYNTREL_FILE_UNAVAILABLE};
#ifdef _WIN32
    win::Handle fd;
#else
    int fd{-1};
#endif
    Reader()=default;
    Reader(const Reader&)=delete;
    ~Reader() {
#if defined(__unix__) || defined(__APPLE__)
        if (fd>=0) ::close(fd);
#endif
    }
};
struct Readers {
    std::vector<std::unique_ptr<Reader>> active;
    bool stdin_active{};
    uint64_t last_token{};
    Pending input_prefix;
};
uint64_t bind_reader(Streams& streams,uint32_t mode,uint64_t limit) {
    if (!streams || streams->active.empty()) return 0;
    auto& reader=*streams->active.back();
    if (mode==SYNTREL_HANDOFF_BYTES || mode==SYNTREL_HANDOFF_TEXT)
        return (reader.mode==SYNTREL_READ_BYTES)==(mode==SYNTREL_HANDOFF_BYTES)?reader.token:0;
    if (mode>SYNTREL_READ_LINE || reader.token || streams->last_token==UINT64_MAX) return 0;
    reader.mode=mode;
    if (mode==SYNTREL_READ_LINE) reader.maximum=std::min(reader.maximum,limit);
    return reader.token=++streams->last_token;
}
ReadResult read_bound(Streams& streams,uint64_t space,uint64_t& remaining,uint64_t token,bool text) {
    if (streams && token) {
        for (std::size_t n=0;n<streams->active.size();++n) {
            const auto& reader=*streams->active[streams->active.size()-1-n];
            if (reader.token!=token) continue;
            if (n>UINT32_MAX || (reader.mode!=SYNTREL_READ_BYTES)!=text) break;
            return pull(streams,space,remaining,static_cast<uint32_t>(n),reader.mode,UINT64_MAX);
        }
    }
    return {SYNTREL_FILE_UNAVAILABLE};
}
void end(Streams& streams) {
    if (!streams || streams->active.empty()) return;
    auto& reader=*streams->active.back();
    if (reader.standard) {
        streams->stdin_active=false;
        // A text loop may exit after yielding a complete prefix with
        // up to three unconsumed bytes already read from the pipe.
        if (!reader.partial.empty()) {
            auto& prefix=streams->input_prefix;
            // A preceding lines() loop can have buffered subsequent data.
            // If that buffer still has a tail, the incomplete scalar came
            // from the same buffer, so rewind without allocating in cleanup.
            if (!prefix.unread().empty()) prefix.pos-=reader.partial.size();
            else prefix.replace(std::move(reader.partial));
        }
    }
    streams->active.pop_back();
}
void end_parent(Streams& streams) {
    // The top reader is being returned. Move only the owning pointers,
    // preserving its token, buffers and address while closing its parent.
    if (!streams || streams->active.size()<2) return;
    auto& active=streams->active;
    active.back().swap(active[active.size()-2]);
    end(streams);
}
#if defined(__unix__) || defined(__APPLE__) || defined(_WIN32)
#ifndef _WIN32
namespace {
struct Descriptor {
    int value;
    explicit Descriptor(int fd=-1):value(fd) {}
    Descriptor(const Descriptor&)=delete;
    Descriptor& operator=(const Descriptor&)=delete;
    ~Descriptor() {if (value>=0) ::close(value);}
};
template<class Operation>
auto retry(Operation operation) {
    auto result=operation();
    while (result<0 && errno==EINTR) result=operation();
    return result;
}
syntrel_file_status from_errno(int code) {
    switch (code) {
    case ENOENT: case ENOTDIR: return SYNTREL_FILE_NOT_FOUND;
    case EACCES: case EPERM: case EROFS: return SYNTREL_FILE_PERMISSION_DENIED;
    case ENAMETOOLONG: case ELOOP: return SYNTREL_FILE_INVALID_PATH;
    case EFBIG: return SYNTREL_FILE_TOO_LARGE;
    case ENOMEM: return SYNTREL_FILE_MEMORY;
    case EISDIR: case ENXIO: case ENODEV: return SYNTREL_FILE_NOT_REGULAR;
    default: return SYNTREL_FILE_IO_FAILURE;
    }
}
syntrel_file_status write_error(int code) {
    if (code==ENOSPC || code==EDQUOT) return SYNTREL_FILE_NO_SPACE;
    return from_errno(code);
}

// A name alone does not establish ownership. Remember the objects created
// by this attempt, including the payload while its descriptor is still open.
struct EntryIdentity {
    // 32-bit Bionic exposes wider stat fields than dev_t and ino_t.
    using Stat=struct stat;
    decltype(Stat::st_dev) device{};
    decltype(Stat::st_ino) inode{};
    void remember(const struct stat& info) {device=info.st_dev;inode=info.st_ino;}
    bool matches(const struct stat& info) const {return device==info.st_dev && inode==info.st_ino;}
    bool at(int dir,const char* name) const {
        struct stat current{};
        return retry([&]{return ::fstatat(dir,name,&current,AT_SYMLINK_NOFOLLOW);})==0 && matches(current);
    }
};
struct Staging {
    int parent;
    const char* name;
    Descriptor directory{-1};
    EntryIdentity folder,payload;
    bool created{},data{};
    // Last member: cleanup runs while the directory handle is still valid.
    process_host::DeadlineCleanup registration;
    Staging(int fd,const char* path):parent(fd),name(path),registration(this,[](void* self) {
        static_cast<Staging*>(self)->clear();
    }) {}
    bool clear() {
        if (!created) return true;
        created=false;
        if (data && payload.at(directory.value,"data"))
            retry([&]{return ::unlinkat(directory.value,"data",0);});
        if (!folder.at(parent,name)) return false;
        return retry([&]{return ::unlinkat(parent,name,AT_REMOVEDIR);})==0;
    }
};
bool valid_path(std::string_view path) {return !path.empty() && path.find('\0')==path.npos;}
#if defined(O_SEARCH)
constexpr int directory_lookup=O_SEARCH;
#elif defined(O_PATH)
constexpr int directory_lookup=O_PATH;
#else
constexpr int directory_lookup=O_RDONLY;
#endif

}

static syntrel_file_status open_regular(std::string_view path,int& fd,struct stat& info) {
    if (!valid_path(path)) return SYNTREL_FILE_INVALID_PATH;
    std::string name(path);
    fd=retry([&]{return ::open(name.c_str(),O_RDONLY|O_NONBLOCK|O_NOCTTY|O_CLOEXEC);});
    if (fd<0) return from_errno(errno);
    // Keep an absent stdin absent, including inside nested file loops.
    if (fd==STDIN_FILENO) {
        int copy=retry([&]{return ::fcntl(fd,F_DUPFD_CLOEXEC,3);});
        int error=errno;
        ::close(fd);
        fd=copy;
        if (fd<0) return from_errno(error);
    }
    if (retry([&]{return ::fstat(fd,&info);})<0) return from_errno(errno);
    return S_ISREG(info.st_mode)?SYNTREL_FILE_OK:SYNTREL_FILE_NOT_REGULAR;
}

using FileInfo=struct stat;
#else
using FileInfo=win::FileInfo;
struct Descriptor { win::Handle value; };
using win::open_regular;
#endif

bool begin(Streams& streams,std::string_view path,uint64_t size,uint64_t maximum) {
    try {
        if (!streams) streams=std::make_shared<Readers>();
        auto reader=std::make_unique<Reader>();
        reader->size=size;reader->maximum=maximum;
        FileInfo info{};
        reader->status=!size || size>maximum?SYNTREL_FILE_TOO_LARGE:open_regular(path,reader->fd,info);
        streams->active.push_back(std::move(reader));
        return true;
    } catch (const std::bad_alloc&) {return false;}
      catch (const std::length_error&) {return false;}
}
bool begin_stdin(Streams& streams,uint64_t size,uint64_t maximum,bool allowed,std::optional<uint32_t> timeout_ms) {
    try {
        if (!streams) streams=std::make_shared<Readers>();
        auto reader=std::make_unique<Reader>();
        reader->size=size;
        reader->maximum=maximum;
        // Workers cannot compete for the process input or block cancellation.
        if (allowed && !tasks::cancellation && !streams->stdin_active) {
            if (!size || size>maximum) reader->status=SYNTREL_FILE_TOO_LARGE;
            else {
#ifdef _WIN32
                reader->status=win::open_stdin(reader->fd,reader->short_reads);
                reader->standard=reader->status==SYNTREL_FILE_OK;
                reader->timeout_ms=timeout_ms;
#else
                reader->fd=retry([]{return ::fcntl(STDIN_FILENO,F_DUPFD_CLOEXEC,3);});
                if (reader->fd>=0) {
                    reader->standard=true;
                    reader->timeout_ms=timeout_ms;
                    struct stat info{};
                    // An unknown descriptor must still honor a requested timeout.
                    reader->short_reads=retry([&]{return ::fstat(reader->fd,&info);})<0 ||
                        !S_ISREG(info.st_mode);
                    reader->status=SYNTREL_FILE_OK;
                } else if (errno!=EBADF) reader->status=from_errno(errno);
#endif
            }
        }
        streams->active.push_back(std::move(reader));
        if (streams->active.back()->standard) streams->stdin_active=true;
        return true;
    } catch (const std::bad_alloc&) {return false;}
      catch (const std::length_error&) {return false;}
}
using Clock=std::chrono::steady_clock;
using Deadline=std::optional<Clock::time_point>;
static Deadline deadline_for(const Reader& reader) {
    if (!reader.timeout_ms || !reader.short_reads) return {};
    return Clock::now()+std::chrono::milliseconds(*reader.timeout_ms);
}
#ifndef _WIN32
// One deadline per yielded chunk, including retries and UTF-8 continuations.
// Never change O_NONBLOCK on a descriptor shared with the host.
static syntrel_file_status wait_input(int fd,Clock::time_point deadline) {
    using namespace std::chrono;
    for (;;) {
        auto left=ceil<milliseconds>(deadline-Clock::now()).count();
        auto timeout=static_cast<int>(std::clamp<int64_t>(left,0,INT_MAX));
        pollfd event{fd,POLLIN,0};
        auto ready=::poll(&event,1,timeout);
        if (ready>0) {
            if (event.revents&POLLNVAL) return SYNTREL_FILE_UNAVAILABLE;
            // A closed pipe can still contain unread data. read distinguishes EOF.
            if (event.revents&(POLLIN|POLLHUP)) return SYNTREL_FILE_OK;
            return SYNTREL_FILE_IO_FAILURE;
        }
        if (ready<0 && errno!=EINTR) return from_errno(errno);
        if (Clock::now()>=deadline) return SYNTREL_FILE_TIMED_OUT;
    }
}
#endif
// Only published bytes count against live payload limits. Do not retain a
// large read allocation for a tiny result (short file, invalid text tail,
// or a file truncated after fstat). Avoid copying ordinary growth slack.
static std::string publish_bytes(std::string&& data) {
    if (data.capacity()>64 && data.size()<data.capacity()/2)
        return std::string(data.data(),data.size());
    return std::move(data);
}
static ReadResult read_block(Readers& streams,Reader& reader,uint64_t size,uint64_t headroom,uint64_t& remaining,
                             Deadline deadline) {
    if (reader.status!=SYNTREL_FILE_OK) return {reader.status};
    if (tasks::cancelled()) return {SYNTREL_FILE_UNAVAILABLE};
    auto limit=std::min({size,headroom,remaining});
    try {
        if (reader.standard && !streams.input_prefix.unread().empty()) {
            // Already charged against the previous loop's input budget.
            if (!headroom) return {SYNTREL_FILE_MEMORY};
            std::string chunk(streams.input_prefix.unread().substr(0,std::min(size,headroom)));
            streams.input_prefix.pos+=chunk.size();
            return {SYNTREL_FILE_OK,std::move(chunk)};
        }
        // A one-byte EOF probe permits an exact budget, without
        // allocating an entire chunk when there are no credits left.
        // Darwin rejects read counts above INT_MAX. A chunk size is an
        // upper bound, so a larger request can span multiple iterations.
        const auto count=static_cast<std::size_t>(limit?std::min<uint64_t>(limit,INT_MAX):1);
        // A pipe or terminal can return just a few bytes even for a
        // multi-MiB request. Keep the read size (observable chunk boundaries)
        // but avoid zero-filling that entire range before each syscall.
        const bool buffered=(reader.short_reads && count>64*1024) || count>16*1024*1024;
        std::string data;
        if (buffered) {
            if (reader.capacity<count) {
                reader.scratch.reset();
                reader.capacity=0;
                reader.scratch=std::make_unique_for_overwrite<char[]>(count);
                reader.capacity=count;
            }
        } else data.resize(count);
        auto* destination=buffered?reader.scratch.get():data.data();
#ifdef _WIN32
        DWORD got{};
        if (auto status=win::receive(reader.fd,destination,count,got,deadline);status!=SYNTREL_FILE_OK)
            return {status};
#else
        ssize_t got;
        for (;;) {
            if (deadline) {
                auto status=wait_input(reader.fd,*deadline);
                if (status!=SYNTREL_FILE_OK) return {status};
            }
            got=::read(reader.fd,destination,count);
            if (got>=0) break;
            if (errno!=EINTR && !(deadline && (errno==EAGAIN || errno==EWOULDBLOCK))) return {from_errno(errno)};
            if (deadline && Clock::now()>=*deadline) return {SYNTREL_FILE_TIMED_OUT};
        }
#endif
        if (!got) return {SYNTREL_FILE_OK};
        if (!limit) return {remaining?SYNTREL_FILE_MEMORY:SYNTREL_FILE_BUDGET};
        if (remaining!=UINT64_MAX) remaining-=static_cast<uint64_t>(got);
        if (buffered) return {SYNTREL_FILE_OK,std::string(destination,static_cast<std::size_t>(got))};
        data.resize(static_cast<std::size_t>(got));
        return {SYNTREL_FILE_OK,publish_bytes(std::move(data))};
    } catch (const std::bad_alloc&) {return {SYNTREL_FILE_MEMORY};}
      catch (const std::length_error&) {return {SYNTREL_FILE_MEMORY};}
}

static ReadResult next_line_impl(Readers& streams,Reader& reader,uint64_t headroom,uint64_t& remaining,uint64_t max_bytes) {
    if (reader.status!=SYNTREL_FILE_OK) return {reader.status};
    auto& pending=reader.standard?streams.input_prefix:reader.file_buffer;
    const auto deadline=deadline_for(reader);
    const auto maximum=std::min(reader.maximum,max_bytes);
    const auto limit=std::min(maximum,headroom);
    const auto overflow=headroom<maximum?SYNTREL_FILE_MEMORY:SYNTREL_FILE_TOO_LARGE;
    try {
        std::string line;
        bool terminated=false;
        auto too_long=[&]() -> ReadResult {
            // Let a subsequent byte loop recover an oversized stdin record.
            if (reader.standard && overflow==SYNTREL_FILE_TOO_LARGE && !line.empty()) {
                line.append(pending.unread());
                pending.replace(std::move(line));
            }
            return {overflow};
        };
        for (;;) {
            if (pending.unread().empty()) {
                // Charge physical input once. Retain the suffix for the next
                // iteration or a different stdin reader after early exit.
                constexpr uint64_t block=16384;
                auto part=read_block(streams,reader,block,block,remaining,deadline);
                if (part.status!=SYNTREL_FILE_OK) {
                    if (part.status==SYNTREL_FILE_TIMED_OUT) pending.replace(std::move(line));
                    return part;
                }
                if (part.bytes.empty()) {
                    if (line.empty()) return part;
                    break;
                }
                pending.replace(std::move(part.bytes));
            }
            auto rest=pending.unread();
            auto newline=rest.find('\n');
            auto fragment=rest.substr(0,newline);
            // Allow one extra byte only for a potential CRLF boundary.
            auto length=line.size()+fragment.size();
            if (length>limit && (length-limit>1 ||
                (fragment.empty()?line.back():fragment.back())!='\r')) return too_long();
            line.append(fragment);
            pending.pos+=fragment.size();
            if (newline!=std::string_view::npos) {
                ++pending.pos;
                terminated=true;
                break;
            }
        }
        auto consumed=line.size()+unsigned(terminated);
        if (terminated && !line.empty() && line.back()=='\r') line.pop_back();
        if (line.size()>limit) return too_long();
        if (!headroom) return {SYNTREL_FILE_MEMORY};
        auto checked=utf8::scan(line);
        if (auto offset=checked.error)
            return {SYNTREL_FILE_INVALID_UTF8,{},reader.delivered+*offset};
        reader.delivered+=consumed;
        bool empty=line.empty();
        return {SYNTREL_FILE_OK,std::move(line),0,empty,checked.scalars};
    } catch (const std::bad_alloc&) {return {SYNTREL_FILE_MEMORY};}
      catch (const std::length_error&) {return {SYNTREL_FILE_MEMORY};}
}
// Bytes from a failed stdin decode belong to the next reader, including
// the first byte of the invalid scalar. The descriptor may be a pipe.
// When a lines() buffer still has a tail, this entire suffix came from
// that buffer. Otherwise reuse the larger half and copy only the smaller.
static void restore_text_tail(Pending& pending,std::string& data,std::size_t split) {
    const auto tail=data.size()-split;
    if (!pending.unread().empty()) {
        // read_block always drains pending before touching the descriptor.
        if (tail<=pending.pos) pending.pos-=tail;
        else {
            // Keep the unconsumed bytes even if a future source can mix
            // descriptor input and read-ahead in a single block.
            auto suffix=data.substr(split);
            suffix.append(pending.unread());
            pending.replace(std::move(suffix));
        }
        data.resize(split);
    } else if (tail>split) {
        auto prefix=data.substr(0,split);
        pending.replace(publish_bytes(std::move(data)));
        pending.pos=split;
        data=std::move(prefix);
    } else {
        pending.replace(data.substr(split));
        data.resize(split);
    }
}

static ReadResult next_text_impl(Readers& streams,Reader& reader,uint64_t headroom,uint64_t& remaining) {
    if (reader.status!=SYNTREL_FILE_OK)
        return {reader.status,{},reader.status==SYNTREL_FILE_INVALID_UTF8?reader.delivered:0};
    try {
        auto deadline=deadline_for(reader);
        std::string data=std::move(reader.partial);
        reader.partial.clear();
        // Normally fill up to the requested byte count. One scalar can
        // exceed that target, but never the actual Text or live budget.
        auto minimum=static_cast<uint64_t>(data.size()+reader.missing);
        reader.missing=0;
        auto target=std::max(reader.size,minimum);
        for (;;) {
            if (target>reader.maximum) {
                if (reader.standard && !data.empty()) restore_text_tail(streams.input_prefix,data,0);
                return {SYNTREL_FILE_TOO_LARGE};
            }
            if (minimum>headroom) return {SYNTREL_FILE_MEMORY};
            auto read=read_block(streams,reader,target-data.size(),headroom-data.size(),remaining,deadline);
            if (read.status!=SYNTREL_FILE_OK) {
                if (read.status==SYNTREL_FILE_TIMED_OUT && !data.empty()) {
                    // Preserve only the incomplete scalar, never a large backing allocation.
                    reader.partial.assign(data.data(),data.size());
                    reader.missing=static_cast<unsigned>(minimum-data.size());
                }
                return read;
            }
            if (read.bytes.empty()) {
                if (data.empty()) return read;
                if (reader.standard) restore_text_tail(streams.input_prefix,data,0);
                return {SYNTREL_FILE_INVALID_UTF8,{},reader.delivered};
            }
            if (data.empty()) data=std::move(read.bytes);
            else data.append(read.bytes);
            auto checked=utf8::scan(data);
            if (checked.error) {
                auto split=*checked.error;
                if (checked.missing) {
                    if (!split) {
                        target=minimum=data.size()+checked.missing;
                        continue;
                    }
                    reader.partial=data.substr(split);
                    reader.missing=checked.missing;
                    data.resize(split);
                } else {
                    if (reader.standard) restore_text_tail(streams.input_prefix,data,split);
                    else data.resize(split);
                    if (!split) return {SYNTREL_FILE_INVALID_UTF8,{},reader.delivered};
                    reader.status=SYNTREL_FILE_INVALID_UTF8;
                }
            }
            auto bytes=publish_bytes(std::move(data));
            reader.delivered+=bytes.size();
            return {SYNTREL_FILE_OK,std::move(bytes),0,false,checked.scalars};
        }
    } catch (const std::bad_alloc&) {return {SYNTREL_FILE_MEMORY};}
      catch (const std::length_error&) {return {SYNTREL_FILE_MEMORY};}
}

// Every reader delivers at most one error. After EOF or an error, a
// manual pull must not consume further input or repeat the diagnostic.
ReadResult pull(Streams& streams,uint64_t space,uint64_t& remaining,uint32_t depth,uint32_t mode,uint64_t limit) {
    if (!streams || depth>=streams->active.size()) return {SYNTREL_FILE_UNAVAILABLE};
    auto& reader=*streams->active[streams->active.size()-1-depth];
    if (reader.token && reader.mode!=mode) return {SYNTREL_FILE_UNAVAILABLE};
    if (reader.finished) return {SYNTREL_FILE_OK};
    ReadResult result{};
    switch (mode) {
    case SYNTREL_READ_BYTES: result=read_block(*streams,reader,reader.size,space,remaining,deadline_for(reader)); break;
    case SYNTREL_READ_TEXT: result=next_text_impl(*streams,reader,space,remaining); break;
    case SYNTREL_READ_LINE: result=next_line_impl(*streams,reader,space,remaining,limit); break;
    default: return {SYNTREL_FILE_UNAVAILABLE};
    }
    reader.finished=result.status!=SYNTREL_FILE_OK || (result.bytes.empty() && !result.empty_line);
    // A bound reader can outlive EOF. Release scratch immediately, but
    // preserve unread stdin bytes and partial scalars for the next reader.
    if (reader.finished) {
        reader.scratch.reset();
        reader.capacity=0;
    }
    if (reader.standard && streams->input_prefix.unread().empty() && streams->input_prefix.pos)
        streams->input_prefix.replace({});
    return result;
}
ReadResult next(Streams& streams,uint64_t space,uint64_t& remaining) {
    return pull(streams,space,remaining,0,SYNTREL_READ_BYTES,UINT64_MAX);
}
ReadResult next_line(Streams& streams,uint64_t space,uint64_t& remaining,uint64_t limit) {
    return pull(streams,space,remaining,0,SYNTREL_READ_LINE,limit);
}
ReadResult next_text(Streams& streams,uint64_t space,uint64_t& remaining) {
    return pull(streams,space,remaining,0,SYNTREL_READ_TEXT,UINT64_MAX);
}

ReadResult read_at(std::string_view path,uint64_t offset,uint64_t count,uint64_t maximum,uint64_t headroom,uint64_t& remaining,ReadGate gate) {
    try {
        Descriptor file;
        FileInfo info{};
        if (auto status=open_regular(path,file.value,info);status!=SYNTREL_FILE_OK) return {status};
        if (info.st_size<0) return {SYNTREL_FILE_IO_FAILURE};
        const auto size=static_cast<uint64_t>(info.st_size);
        // Clamp before converting to off_t or adding a possibly unbounded count.
        const auto length=offset<size?std::min(count,size-offset):0;
        if (length>maximum) return {SYNTREL_FILE_TOO_LARGE};
        if (gate.allow && !gate.allow(gate.state,length)) return {SYNTREL_FILE_UNAVAILABLE};
        if (length>remaining) return {SYNTREL_FILE_BUDGET};
        if (!headroom || length>headroom) return {SYNTREL_FILE_MEMORY};
        std::string data;
        if (length>data.max_size()) return {SYNTREL_FILE_TOO_LARGE};
        data.resize(static_cast<size_t>(length));
        size_t pos=0;
        while (pos<length) {
            if (tasks::cancelled()) return {SYNTREL_FILE_UNAVAILABLE};
            auto chunk=std::min<size_t>(data.size()-pos,65536);
#ifdef _WIN32
            DWORD n{};
            if (!pos && !win::seek(file.value,offset)) return {SYNTREL_FILE_IO_FAILURE};
            if (auto status=win::receive(file.value,data.data()+pos,chunk,n);status!=SYNTREL_FILE_OK) return {status};
#else
            auto n=retry([&]{return ::pread(file.value,data.data()+pos,chunk,static_cast<off_t>(offset+pos));});
            if (n<0) return {from_errno(errno)};
#endif
            // A short final read after fstat means the file shrank mid-operation.
            if (!n) return {SYNTREL_FILE_IO_FAILURE};
            pos+=static_cast<size_t>(n);
            if (remaining!=UINT64_MAX) remaining-=static_cast<uint64_t>(n);
        }
        return {SYNTREL_FILE_OK,publish_bytes(std::move(data))};
    } catch (const std::bad_alloc&) {return {SYNTREL_FILE_MEMORY};}
      catch (const std::length_error&) {return {SYNTREL_FILE_MEMORY};}
}

ReadResult read(std::string_view path,uint64_t maximum,uint64_t headroom,uint64_t& remaining,bool text,ReadGate gate) {
    try {
        Descriptor file;
        FileInfo info{};
        if (auto status=open_regular(path,file.value,info);status!=SYNTREL_FILE_OK) return {status};

        if (gate.allow) {
            if (info.st_size<0) return {SYNTREL_FILE_IO_FAILURE};
            maximum=static_cast<uint64_t>(info.st_size);
            if (!gate.allow(gate.state,maximum)) return {SYNTREL_FILE_UNAVAILABLE};
        }
        const auto remaining_at_open=remaining;
        const auto limit=std::min({maximum,headroom,remaining_at_open});
        auto exceeded=[&] {
            if (limit==maximum) return SYNTREL_FILE_TOO_LARGE;
            if (limit==remaining_at_open) return SYNTREL_FILE_BUDGET;
            return SYNTREL_FILE_MEMORY;
        };
        if (info.st_size>0 && static_cast<uint64_t>(info.st_size)>limit) return {exceeded()};
        if (!headroom) return {SYNTREL_FILE_MEMORY}; // Empty blobs also take one byte of live budget.
        std::string data;
        // The size hint passed all three read budgets. Still check each
        // read because the file can grow or shrink after fstat.
        if (info.st_size>0) data.reserve(static_cast<std::size_t>(info.st_size));
        char buffer[8192];
        while (true) {
            if (tasks::cancelled()) return {SYNTREL_FILE_UNAVAILABLE};
            auto available=limit-data.size();
            auto chunk=available?std::min<uint64_t>(available,sizeof(buffer)):1;
#ifdef _WIN32
            DWORD got{};
            if (auto status=win::receive(file.value,buffer,chunk,got);status!=SYNTREL_FILE_OK) return {status};
#else
            auto got=retry([&]{return ::read(file.value,buffer,chunk);});
            if (got<0) return {from_errno(errno)};
#endif
            if (!got) break;
            if (!available) return {exceeded()};
            if (remaining!=UINT64_MAX) remaining-=static_cast<uint64_t>(got);
            data.append(buffer,static_cast<std::size_t>(got));
        }
        if (gate.allow && data.size()!=maximum) return {SYNTREL_FILE_IO_FAILURE};
        if (text) {
            auto checked=utf8::scan(data);
            if (checked.error) return {SYNTREL_FILE_INVALID_UTF8,{},*checked.error};
            return {SYNTREL_FILE_OK,publish_bytes(std::move(data)),0,false,checked.scalars};
        }
        return {SYNTREL_FILE_OK,publish_bytes(std::move(data))};
    } catch (const std::bad_alloc&) {return {SYNTREL_FILE_MEMORY};}
      catch (const std::length_error&) {return {SYNTREL_FILE_MEMORY};}
}

static Blocks single(const std::string_view& bytes) {
    return {&bytes,1,[](const void* src,std::size_t){return *static_cast<const std::string_view*>(src);}};
}

static std::optional<uint64_t> measure(Blocks blocks,uint64_t remaining) {
    uint64_t size=0;
    for (std::size_t i=0;i<blocks.count;++i) {
        auto n=blocks.at(blocks.source,i).size();
        if (n>remaining-size) return {};
        size+=n;
    }
    return size;
}

syntrel_file_status append(std::string_view path,std::string_view bytes,uint64_t& remaining,uint64_t expected,
                           std::string_view prefix,bool replace) {
    return commit_blocks(path,single(bytes),remaining,expected,prefix,replace);
}
#ifdef _WIN32
syntrel_file_status write_blocks(std::string_view path,Blocks blocks,uint64_t& remaining,bool sync_data,bool exclusive) {
    try {
        auto destination=win::local_path(path);
        if (destination.empty()) return SYNTREL_FILE_INVALID_PATH;
        auto size=measure(blocks,remaining);
        if (!size) return SYNTREL_FILE_BUDGET;
        if (remaining!=UINT64_MAX) remaining-=*size;
        return win::publish(destination,blocks,sync_data,nullptr,exclusive);
    } catch (const std::bad_alloc&) {return SYNTREL_FILE_MEMORY;}
      catch (const std::length_error&) {return SYNTREL_FILE_MEMORY;}
}
syntrel_file_status write(std::string_view path,std::string_view bytes,uint64_t& remaining,bool sync_data) {
    return write_blocks(path,single(bytes),remaining,sync_data);
}
syntrel_file_status commit_blocks(std::string_view path,Blocks blocks,uint64_t& remaining,uint64_t expected,
                                  std::string_view prefix,bool replace,bool remove) {
    if (remove && (!replace || prefix.size()!=expected || blocks.count!=0)) return SYNTREL_FILE_IO_FAILURE;
    try {
        auto name=win::local_path(path);
        if (name.empty()) return SYNTREL_FILE_INVALID_PATH;
        auto size=measure(blocks,remaining);
        if (!size) return SYNTREL_FILE_BUDGET;
        return win::commit(name,blocks,*size,remaining,expected,prefix,replace,remove);
    } catch (const std::bad_alloc&) {return SYNTREL_FILE_MEMORY;}
      catch (const std::length_error&) {return SYNTREL_FILE_MEMORY;}
}
#else
static syntrel_file_status send_all(int fd,Blocks blocks,detail::WriteCall send_bytes) {
    // POSIX guarantees at least 16 slots. A partial write may stop inside any slot.
    std::size_t next=0;
    std::string_view pending;
    while (next<blocks.count || !pending.empty()) {
        struct iovec vec[16];
        int count=0;
        std::size_t total=0;
        while (count<16 && total<INT_MAX && (next<blocks.count || !pending.empty())) {
            if (pending.empty()) pending=blocks.at(blocks.source,next++);
            if (pending.empty()) continue;
            auto n=std::min<std::size_t>(pending.size(),INT_MAX-total);
            vec[count++]={const_cast<char*>(pending.data()),n};
            total+=n;
            pending.remove_prefix(n);
        }
        int first=0;
        while (first<count) {
            auto n=retry([&]{
                if (first+1==count || send_bytes!=::write)
                    return send_bytes(fd,vec[first].iov_base,vec[first].iov_len);
                return ::writev(fd,vec+first,count-first);
            });
            if (n<0) return write_error(errno);
            if (!n) return SYNTREL_FILE_IO_FAILURE;
            auto done=static_cast<std::size_t>(n);
            while (first<count && done>=vec[first].iov_len) done-=vec[first++].iov_len;
            if (done) {
                if (first==count) return SYNTREL_FILE_IO_FAILURE;
                vec[first].iov_base=static_cast<char*>(vec[first].iov_base)+done;
                vec[first].iov_len-=done;
            }
        }
    }
    return SYNTREL_FILE_OK;
}

static syntrel_file_status publish(std::string_view,Blocks,uint64_t&,detail::WriteCall,detail::SyncCall,int,bool=false);

syntrel_file_status commit_blocks(std::string_view path,Blocks blocks,uint64_t& remaining,uint64_t expected,
                                  std::string_view prefix,bool replace,bool remove) {
    if (remove && (!replace || prefix.size()!=expected || blocks.count!=0)) return SYNTREL_FILE_IO_FAILURE;
    if (!valid_path(path)) return SYNTREL_FILE_INVALID_PATH;
    auto size=measure(blocks,remaining);
    if (!size) return SYNTREL_FILE_BUDGET;
    try {
        std::string name(path);
        const int flags=(prefix.empty()?O_WRONLY:O_RDWR)|O_APPEND|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|
            ((expected || replace || !prefix.empty())?0:O_CREAT);
        Descriptor fd(retry([&]{return ::open(name.c_str(),flags,0600);}));
        if (fd.value<0) return write_error(errno);
        struct stat info{};
        if (::fstat(fd.value,&info)<0) return write_error(errno);
        if (!S_ISREG(info.st_mode)) return SYNTREL_FILE_NOT_REGULAR;
        // Cooperating appenders hold the same inode lock through fsync.
        if (tasks::cancellation) {
            // A reactor being closed must be able to join a worker waiting
            // behind another writer. Once writing begins, always finish sync.
            for (;;) {
                if (tasks::cancelled()) return SYNTREL_FILE_UNAVAILABLE;
                if (::flock(fd.value,LOCK_EX|LOCK_NB)==0) break;
                if (errno==EINTR) continue;
                if (errno!=EWOULDBLOCK && errno!=EAGAIN) return write_error(errno);
                ::poll(nullptr,0,2);
            }
        } else if (retry([&]{return ::flock(fd.value,LOCK_EX);})<0) return write_error(errno);
        if (::fstat(fd.value,&info)<0) return write_error(errno);
        // An open descriptor may have waited behind a rename of this path.
        EntryIdentity locked;
        locked.remember(info);
        if (!locked.at(AT_FDCWD,name.c_str()) || static_cast<uint64_t>(info.st_size)!=expected ||
            prefix.size()>expected) return SYNTREL_FILE_SIZE_CHANGED;
        if (prefix.size()>remaining-*size) return SYNTREL_FILE_BUDGET;
        for (off_t pos=0;!prefix.empty();) {
            char buffer[4096];
            auto n=retry([&]{return ::pread(fd.value,buffer,std::min(sizeof(buffer),prefix.size()),pos);});
            if (n<0) return write_error(errno);
            if (remaining!=UINT64_MAX) remaining-=n;
            if (!n || prefix.substr(0,n)!=std::string_view(buffer,n)) return SYNTREL_FILE_SIZE_CHANGED;
            prefix.remove_prefix(n);
            pos+=n;
        }
        if (replace) {
            if (info.st_nlink!=1 || info.st_uid!=::geteuid()) return SYNTREL_FILE_PERMISSION_DENIED;
            if (remove) {
                if (!locked.at(AT_FDCWD,name.c_str())) return SYNTREL_FILE_SIZE_CHANGED;
                return ::unlink(name.c_str())==0?SYNTREL_FILE_OK:write_error(errno);
            }
            return publish(path,blocks,remaining,::write,::fsync,fd.value);
        }
        struct rlimit limit{};
        if (::getrlimit(RLIMIT_FSIZE,&limit)<0) return write_error(errno);
        if (limit.rlim_cur!=RLIM_INFINITY &&
            (expected>limit.rlim_cur || *size>limit.rlim_cur-expected)) return SYNTREL_FILE_TOO_LARGE;
        if (remaining!=UINT64_MAX) remaining-=*size;
        auto sent=send_all(fd.value,blocks,::write);
        if (sent!=SYNTREL_FILE_OK) return sent;
        if (retry([&]{return ::fsync(fd.value);})<0) return write_error(errno);
        auto closed=::close(fd.value);
        fd.value=-1;
        return closed<0?write_error(errno):SYNTREL_FILE_OK;
    } catch (const std::bad_alloc&) {return SYNTREL_FILE_MEMORY;}
      catch (const std::length_error&) {return SYNTREL_FILE_MEMORY;}
}
syntrel_file_status write(std::string_view path,std::string_view bytes,uint64_t& remaining,bool sync_data) {
    return detail::write_using(path,bytes,remaining,::write,sync_data?::fsync:nullptr);
}

syntrel_file_status detail::write_using(std::string_view path,std::string_view bytes,uint64_t& remaining,WriteCall send_bytes,
                                         SyncCall sync_data,int locked) {
    return publish(path,single(bytes),remaining,send_bytes,sync_data,locked);
}

syntrel_file_status write_blocks(std::string_view path,Blocks blocks,uint64_t& remaining,bool sync_data,bool exclusive) {
    return publish(path,blocks,remaining,::write,sync_data?::fsync:nullptr,-1,exclusive);
}

#if defined(__APPLE__)
// Darwin may attach the same provenance record to every new file. Never
// publish a clone carrying additional metadata from the previous inode.
static bool same_metadata(int baseline,int other) {
    constexpr char key[]="com.apple.provenance";
    char a[sizeof(key)],b[sizeof(key)];
    auto n=::flistxattr(baseline,a,sizeof(a),0);
    if (n<0 || ::flistxattr(other,b,sizeof(b),0)!=n) return false;
    if (!n) return true;
    if (n!=sizeof(key) || std::memcmp(a,key,n) || std::memcmp(b,key,n)) return false;
    char x[128],y[128];
    n=::fgetxattr(baseline,key,x,sizeof(x),0,0);
    return n>=0 && ::fgetxattr(other,key,y,sizeof(y),0,0)==n && !std::memcmp(x,y,n);
}
#endif

// Clone only the data of an already locked file. The ordinary staging file
// defines the permissions of the new inode, including the caller's umask.
static bool clone_payload(int source,int stage,Descriptor& file,struct stat& opened) {
#if defined(__APPLE__)
    struct stat original{};
    if (::fstat(source,&original)<0 || original.st_flags || (original.st_mode&07000) ||
        (opened.st_mode&07777)!=0600 || !same_metadata(file.value,source)) return false;
    if (::fclonefileat(source,stage,"clone",CLONE_NOOWNERCOPY)<0) return false;
    Descriptor copy(::openat(stage,"clone",O_RDWR|O_CLOEXEC|O_NOFOLLOW));
    struct stat cloned{};
    if (copy.value<0 || ::fchmod(copy.value,0600)<0 || ::fstat(copy.value,&cloned)<0 || !S_ISREG(cloned.st_mode) ||
        cloned.st_size!=original.st_size || cloned.st_mode!=opened.st_mode ||
        cloned.st_uid!=opened.st_uid || cloned.st_gid!=opened.st_gid ||
        cloned.st_flags || !same_metadata(file.value,copy.value) ||
        ::renameat(stage,"clone",stage,"data")<0) {
        retry([&]{return ::unlinkat(stage,"clone",0);});
        return false;
    }
    std::swap(file.value,copy.value);
    opened=cloned;
    return true;
#elif defined(__linux__) && defined(FICLONE)
    (void)stage;
    (void)opened;
    return ::ioctl(file.value,FICLONE,source)==0;
#else
    (void)source;
    (void)stage;
    (void)file;
    (void)opened;
    return false;
#endif
}

// Compare against the staged clone. Never infer identity from a checksum.
// A failed or short comparison simply makes that range dirty.
static syntrel_file_status patch_clone(int dest,Blocks blocks,uint64_t size) {
    constexpr std::size_t unit=4096,window=16*unit;
    auto buffer=std::make_unique<char[]>(2*window);
    auto old=buffer.get(),desired=old+window;
    std::size_t index=0;
    std::string_view pending;
    for (uint64_t offset=0;offset<size;) {
        // Keep comparison boundaries aligned even with many tiny input spans.
        auto n=static_cast<std::size_t>(std::min<uint64_t>(window,size-offset));
        for (std::size_t filled=0;filled<n;) {
            if (pending.empty()) pending=blocks.at(blocks.source,index++);
            if (pending.empty()) continue;
            auto take=std::min(n-filled,pending.size());
            std::memcpy(desired+filled,pending.data(),take);
            pending.remove_prefix(take);
            filled+=take;
        }
        auto got=retry([&]{return ::pread(dest,old,n,static_cast<off_t>(offset));});
        auto equal=[&](std::size_t pos) {
            auto width=std::min(unit,n-pos);
            return got>=0 && pos+width<=static_cast<std::size_t>(got) &&
                !std::memcmp(old+pos,desired+pos,width);
        };
        for (std::size_t pos=0;pos<n;) {
            auto end=std::min(n,pos+unit);
            if (equal(pos)) {
                pos=end;
                continue;
            }
            while (end<n && !equal(end)) end=std::min(n,end+unit);
            while (pos<end) {
                auto wrote=retry([&]{return ::pwrite(dest,desired+pos,end-pos,static_cast<off_t>(offset+pos));});
                if (wrote<0) return write_error(errno);
                if (!wrote) return SYNTREL_FILE_IO_FAILURE;
                pos+=wrote;
            }
        }
        offset+=n;
    }
    if (retry([&]{return ::ftruncate(dest,static_cast<off_t>(size));})<0) return write_error(errno);
    return SYNTREL_FILE_OK;
}

static syntrel_file_status publish(std::string_view path,Blocks blocks,uint64_t& remaining,detail::WriteCall send_bytes,
                                   detail::SyncCall sync_data,int locked,bool exclusive) {
    if (!valid_path(path)) return SYNTREL_FILE_INVALID_PATH;
    auto slash=path.rfind('/');
    auto leaf=slash==path.npos?path:path.substr(slash+1);
    if (leaf.empty() || leaf=="." || leaf=="..") return SYNTREL_FILE_INVALID_PATH;
    auto size=measure(blocks,remaining);
    if (!size) return SYNTREL_FILE_BUDGET;
    if (remaining!=UINT64_MAX) remaining-=*size;
    struct rlimit size_limit{};
    if (::getrlimit(RLIMIT_FSIZE,&size_limit)<0) return write_error(errno);
    if (size_limit.rlim_cur!=RLIM_INFINITY && *size>size_limit.rlim_cur)
        return SYNTREL_FILE_TOO_LARGE;
    try {
        std::string directory(slash==path.npos?std::string_view("."):path.substr(0,slash+1));
        std::string destination(leaf);
        Descriptor parent(retry([&]{return ::open(directory.c_str(),(locked<0?directory_lookup:O_RDONLY)|O_DIRECTORY|O_CLOEXEC);}));
        if (parent.value<0) return write_error(errno);

        static std::atomic<uint64_t> next{};
        char name[96];
        for (int attempt=0;attempt<64;++attempt) {
            std::snprintf(name,sizeof(name),".syntrel-write-%ld-%llu",static_cast<long>(::getpid()),
                          static_cast<unsigned long long>(next.fetch_add(1,std::memory_order_relaxed)));
            if (destination==name) continue;
            Staging staging(parent.value,name);
            auto& stage=staging.directory;
            {
                auto held=process_host::DeadlineCleanup::guard();
                if (retry([&]{return ::mkdirat(parent.value,name,0700);})<0) {
                    if (errno==EEXIST) continue;
                    return write_error(errno);
                }
                struct stat created{};
                if (retry([&]{return ::fstatat(parent.value,name,&created,AT_SYMLINK_NOFOLLOW);})<0)
                    return write_error(errno);
                if (!S_ISDIR(created.st_mode) || created.st_uid!=::geteuid()) return SYNTREL_FILE_PERMISSION_DENIED;
                staging.folder.remember(created);
                staging.created=true;
                stage.value=retry([&]{return ::openat(parent.value,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);});
                if (stage.value<0) return write_error(errno);
            }
            struct stat identity{};
            if (retry([&]{return ::fstat(stage.value,&identity);})<0) return write_error(errno);
            if (!staging.folder.matches(identity)) return SYNTREL_FILE_IO_FAILURE;
            if (identity.st_uid!=::geteuid() || (identity.st_mode&0077)) return SYNTREL_FILE_PERMISSION_DENIED;
#if defined(__APPLE__)
            // Darwin extended ACLs are inherited independently of the mode bits.
            auto empty_acl=::acl_init(0);
            if (!empty_acl) return write_error(errno);
            auto applied=::acl_set_fd_np(stage.value,empty_acl,ACL_TYPE_EXTENDED);
            auto acl_error=errno;
            ::acl_free(empty_acl);
            if (applied<0 && acl_error!=ENOTSUP) return write_error(acl_error);
#endif

            // Keep the staging entry private, even if other users can rename
            // entries in the destination directory.
            Descriptor file(-1);
            const bool candidate=locked>=0 && remaining==UINT64_MAX && *size>=65536 && *size<=INT64_MAX &&
                (::fcntl(locked,F_GETFL)&O_ACCMODE)==O_RDWR;
            bool cloned=false;
            {
                auto held=process_host::DeadlineCleanup::guard();
                file.value=retry([&]{return ::openat(stage.value,"data",(candidate?O_RDWR:O_WRONLY)|O_CREAT|O_EXCL|O_CLOEXEC,0600);});
                if (file.value<0) return write_error(errno);
                struct stat opened{};
                if (retry([&]{return ::fstat(file.value,&opened);})<0) return write_error(errno);
                // Keep bounded I/O deterministic. Only unmetered replacements
                // with a readable source can spend extra reads on comparison.
                if (candidate) cloned=clone_payload(locked,stage.value,file,opened);
                staging.payload.remember(opened);
                staging.data=true;
            }
#if defined(__linux__) && defined(FICLONE)
            // Even a failed range clone can have copied some extents.
            if (candidate && !cloned && retry([&]{return ::ftruncate(file.value,0);})<0)
                return write_error(errno);
#endif
            auto sent=cloned?patch_clone(file.value,blocks,*size):send_all(file.value,blocks,send_bytes);
            if (sent!=SYNTREL_FILE_OK) return sent;
            // Surface delayed write errors while the original destination is
            // still intact. Keep this potentially blocking call outside the
            // deadline guard. This does not sync the later directory rename.
            if (sync_data && retry([&]{return sync_data(file.value);})<0) return write_error(errno);
            const auto closed=::close(file.value);
            file.value=-1;
            if (closed<0) return write_error(errno);
            auto held=process_host::DeadlineCleanup::guard();
            if (!staging.folder.at(parent.value,name) || !staging.payload.at(stage.value,"data"))
                return SYNTREL_FILE_IO_FAILURE;
            if (locked>=0) {
                struct stat current{};
                if (::fstat(locked,&current)<0) return write_error(errno);
                EntryIdentity target;
                target.remember(current);
                if (!target.at(parent.value,destination.c_str())) return SYNTREL_FILE_SIZE_CHANGED;
            }
            if (exclusive) {
                // Only publish complete data. linkat never replaces a competing name.
                if (::linkat(stage.value,"data",parent.value,destination.c_str(),0)<0)
                    return errno==EEXIST?SYNTREL_FILE_SIZE_CHANGED:write_error(errno);
            } else {
                if (::renameat(stage.value,"data",parent.value,destination.c_str())<0)
                    return write_error(errno);
                staging.data=false;
            }
            const bool cleaned=staging.clear();
            if (locked>=0 && retry([&]{return ::fsync(parent.value);})<0)
                return SYNTREL_FILE_PUBLISHED_CLEANUP_ERROR;
            return cleaned?SYNTREL_FILE_OK:SYNTREL_FILE_PUBLISHED_CLEANUP_ERROR;
        }
        return SYNTREL_FILE_IO_FAILURE;
    } catch (const std::bad_alloc&) {return SYNTREL_FILE_MEMORY;}
      catch (const std::length_error&) {return SYNTREL_FILE_MEMORY;}
}
#endif
#else
bool begin_stdin(Streams&,uint64_t,uint64_t,bool,std::optional<uint32_t>) {return true;}
bool begin(Streams&,std::string_view,uint64_t,uint64_t) {return true;}
ReadResult pull(Streams&,uint64_t,uint64_t&,uint32_t,uint32_t,uint64_t) {return {SYNTREL_FILE_UNAVAILABLE};}
ReadResult next(Streams&,uint64_t,uint64_t&) {return {SYNTREL_FILE_UNAVAILABLE};}
ReadResult next_line(Streams&,uint64_t,uint64_t&,uint64_t) {return {SYNTREL_FILE_UNAVAILABLE};}
ReadResult next_text(Streams&,uint64_t,uint64_t&) {return {SYNTREL_FILE_UNAVAILABLE};}
ReadResult read_at(std::string_view,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t&,ReadGate) {return {SYNTREL_FILE_UNAVAILABLE};}
ReadResult read(std::string_view,uint64_t,uint64_t,uint64_t&,bool,ReadGate) {return {SYNTREL_FILE_UNAVAILABLE};}
syntrel_file_status commit_blocks(std::string_view,Blocks,uint64_t&,uint64_t,std::string_view,bool,bool) {return SYNTREL_FILE_UNAVAILABLE;}
syntrel_file_status write_blocks(std::string_view,Blocks,uint64_t&,bool,bool) {return SYNTREL_FILE_UNAVAILABLE;}
syntrel_file_status append(std::string_view,std::string_view,uint64_t&,uint64_t,std::string_view,bool) {return SYNTREL_FILE_UNAVAILABLE;}
syntrel_file_status write(std::string_view,std::string_view,uint64_t&,bool) {return SYNTREL_FILE_UNAVAILABLE;}
#endif
}

namespace {
std::string_view view(const uint8_t* data,uint64_t size) {
    return size?std::string_view(reinterpret_cast<const char*>(data),static_cast<std::size_t>(size)):std::string_view{};
}
}
extern "C" uint64_t syntrel_stream_default_size(syntrel_blob_context* context) {
    return lang::files::automatic_chunk_size(syntrel_blob_domain(context)->value_limit);
}
extern "C" int32_t syntrel_stdin_begin_timed(syntrel_blob_context* context,uint64_t size,uint32_t timeout_ms) {
    return lang::files::begin_stdin(lang::detail::streams(context),size,syntrel_blob_domain(context)->value_limit,true,timeout_ms);
}
extern "C" int32_t syntrel_stdin_begin(syntrel_blob_context* context,uint64_t size) {
    return lang::files::begin_stdin(lang::detail::streams(context),size,syntrel_blob_domain(context)->value_limit,true);
}
extern "C" int32_t syntrel_stream_begin(syntrel_blob_context* context,const uint8_t* path,uint64_t path_size,uint64_t size) {
    return lang::files::begin(lang::detail::streams(context),view(path,path_size),size,syntrel_blob_domain(context)->value_limit);
}
extern "C" void syntrel_stream_end(syntrel_blob_context* context) {
    lang::files::end(lang::detail::streams(context));
}
extern "C" void syntrel_stream_end_parent(syntrel_blob_context* context) {
    lang::files::end_parent(lang::detail::streams(context));
}
extern "C" uint64_t syntrel_stream_bind(syntrel_blob_context* context,uint32_t mode,uint64_t limit) {
    return lang::files::bind_reader(lang::detail::streams(context),mode,limit);
}
static syntrel_blob* stream_result(syntrel_blob_context* context,syntrel_file_result* outcome,
                                    lang::files::ReadResult result) {
    *outcome={static_cast<uint32_t>(result.status),0,result.offset};
    if (result.status!=SYNTREL_FILE_OK || (result.bytes.empty() && !result.empty_line)) return nullptr;
    auto* blob=lang::detail::adopt_blob(context,std::move(result.bytes),result.scalars);
    if (!blob) outcome->status=SYNTREL_FILE_MEMORY;
    return blob;
}
extern "C" syntrel_blob* syntrel_stream_pull(syntrel_blob_context* context,uint64_t* remaining,
        syntrel_file_result* outcome,uint32_t depth,uint32_t mode,uint64_t max_bytes) {
    auto* account=syntrel_blob_domain(context)->account;
    return stream_result(context,outcome,lang::files::pull(lang::detail::streams(context),
        account->limit-account->live,*remaining,depth,mode,max_bytes));
}
extern "C" syntrel_blob* syntrel_reader_next(syntrel_blob_context* context,uint64_t* remaining,
        syntrel_file_result* outcome,uint64_t token,uint32_t text) {
    auto* account=syntrel_blob_domain(context)->account;
    return stream_result(context,outcome,lang::files::read_bound(lang::detail::streams(context),
        account->limit-account->live,*remaining,token,text!=0));
}
// Preserve runtime entry points used by previously compiled objects.
extern "C" syntrel_blob* syntrel_stream_next(syntrel_blob_context* context,uint64_t* remaining,uint32_t* status) {
    syntrel_file_result outcome{};
    auto* value=syntrel_stream_pull(context,remaining,&outcome,0,SYNTREL_READ_BYTES,UINT64_MAX);
    *status=outcome.status;
    return value;
}
extern "C" syntrel_blob* syntrel_stream_text_next(syntrel_blob_context* context,uint64_t* remaining,syntrel_file_result* outcome) {
    return syntrel_stream_pull(context,remaining,outcome,0,SYNTREL_READ_TEXT,UINT64_MAX);
}
extern "C" syntrel_blob* syntrel_stream_line_limited(syntrel_blob_context* context,uint64_t* remaining,
                                                       syntrel_file_result* outcome,uint64_t max_bytes) {
    return syntrel_stream_pull(context,remaining,outcome,0,SYNTREL_READ_LINE,max_bytes);
}
extern "C" syntrel_blob* syntrel_stream_line_next(syntrel_blob_context* context,uint64_t* remaining,syntrel_file_result* outcome) {
    return syntrel_stream_pull(context,remaining,outcome,0,SYNTREL_READ_LINE,UINT64_MAX);
}
extern "C" syntrel_blob* syntrel_files_read(syntrel_blob_context* context,const uint8_t* path,uint64_t size,
                                               uint64_t* remaining,int32_t text,syntrel_file_result* outcome) {
    return syntrel_files_read_limited(context,path,size,remaining,text,outcome,UINT64_MAX);
}
extern "C" syntrel_blob* syntrel_files_read_at(syntrel_blob_context* context,const uint8_t* path,uint64_t size,
                                               uint64_t* remaining,syntrel_file_result* outcome,uint64_t offset,uint64_t count) {
    const auto* domain=syntrel_blob_domain(context);
    auto result=lang::files::read_at(view(path,size),offset,count,domain->value_limit,
                                     domain->account->limit-domain->account->live,*remaining);
    *outcome={static_cast<uint32_t>(result.status),0,result.offset};
    return result.status==SYNTREL_FILE_OK?
        lang::detail::adopt_blob(context,std::move(result.bytes),result.scalars):nullptr;
}
extern "C" syntrel_blob* syntrel_files_read_limited(syntrel_blob_context* context,const uint8_t* path,uint64_t size,
                                                       uint64_t* remaining,int32_t text,syntrel_file_result* outcome,
                                                       uint64_t max_bytes) {
    const auto* domain=syntrel_blob_domain(context);
    auto result=lang::files::read(view(path,size),std::min<uint64_t>(domain->value_limit,max_bytes),
                                  domain->account->limit-domain->account->live,*remaining,text!=0);
    *outcome={static_cast<uint32_t>(result.status),0,result.offset};
    return result.status==SYNTREL_FILE_OK?
        lang::detail::adopt_blob(context,std::move(result.bytes),result.scalars):nullptr;
}
static std::string_view block_at(const void* slots,std::size_t index) {
    const syntrel_blob* value;
    std::memcpy(&value,static_cast<const uint8_t*>(slots)+index*sizeof(value),sizeof(value));
    return view(syntrel_blob_data(value),syntrel_blob_byte_length(value));
}
extern "C" uint32_t syntrel_files_commit_blocks(const uint8_t* path,uint64_t path_size,const uint8_t* slots,uint64_t count,
                                                uint64_t* remaining,uint64_t expected,const uint8_t* prefix,uint64_t prefix_size,uint32_t replace) {
    if ((count && !slots) || count>SIZE_MAX/sizeof(syntrel_blob*)) return SYNTREL_FILE_IO_FAILURE;
    return lang::files::commit_blocks(view(path,path_size),{slots,static_cast<std::size_t>(count),block_at},
                                      *remaining,expected,view(prefix,prefix_size),replace!=0);
}
extern "C" uint32_t syntrel_files_write_blocks(const uint8_t* path,uint64_t path_size,const uint8_t* slots,uint64_t count,
                                               uint64_t* remaining,uint32_t sync_data) {
    if ((count && !slots) || count>SIZE_MAX/sizeof(syntrel_blob*)) return SYNTREL_FILE_IO_FAILURE;
    return lang::files::write_blocks(view(path,path_size),{slots,static_cast<std::size_t>(count),block_at},*remaining,sync_data!=0);
}
syntrel_file_status lang::files::create_bytes(std::string_view path,std::string_view bytes,uint64_t& remaining) {
    Blocks blocks{&bytes,1,[](const void* src,std::size_t){return *static_cast<const std::string_view*>(src);}};
    return write_blocks(path,blocks,remaining,true,true);
}
extern "C" uint32_t syntrel_files_create_bytes(const uint8_t* path,uint64_t path_size,const uint8_t* data,uint64_t size,
                                               uint64_t* remaining) {
    return lang::files::create_bytes(view(path,path_size),view(data,size),*remaining);
}
syntrel_file_status lang::files::remove_if(std::string_view path,std::string_view expected,uint64_t& remaining) {
    return commit_blocks(path,{},remaining,expected.size(),expected,true,true);
}
extern "C" uint32_t syntrel_files_remove_if(const uint8_t* path,uint64_t path_size,const uint8_t* expected,uint64_t size,
                                            uint64_t* remaining) {
    return lang::files::remove_if(view(path,path_size),view(expected,size),*remaining);
}
extern "C" uint32_t syntrel_files_commit(const uint8_t* path,uint64_t path_size,const uint8_t* data,uint64_t size,
                                          uint64_t* remaining,uint64_t expected,const uint8_t* prefix,uint64_t prefix_size,uint32_t replace) {
    return lang::files::append(view(path,path_size),view(data,size),*remaining,expected,view(prefix,prefix_size),replace!=0);
}
extern "C" uint32_t syntrel_files_append(const uint8_t* path,uint64_t path_size,const uint8_t* data,
                                         uint64_t size,uint64_t* remaining,uint64_t expected) {
    return lang::files::append(view(path,path_size),view(data,size),*remaining,expected);
}
extern "C" uint32_t syntrel_files_write(const uint8_t* path,uint64_t path_size,const uint8_t* data,
                                         uint64_t size,uint64_t* remaining) {
    return lang::files::write(view(path,path_size),view(data,size),*remaining);
}
extern "C" uint32_t syntrel_files_write_with_sync(const uint8_t* path,uint64_t path_size,const uint8_t* data,
                                                   uint64_t size,uint64_t* remaining,uint32_t sync_data) {
    return lang::files::write(view(path,path_size),view(data,size),*remaining,sync_data!=0);
}
