#include "lang/child_process.hpp"
#include "lang/process_deadline.hpp"
#include <cstring>

#if defined(__APPLE__)
#define LANG_CHILD_CAN_SPAWN 1
#elif defined(__linux__) && defined(__GLIBC__)
#if __GLIBC_PREREQ(2,34)
#define LANG_CHILD_CAN_SPAWN 1
#endif
#endif

#if defined(LANG_CHILD_CAN_SPAWN)
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <new>
#include <poll.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#if defined(__APPLE__)
#include <crt_externs.h>
#endif
#endif

namespace lang::child_process {
#if defined(LANG_CHILD_CAN_SPAWN)
namespace {
using Clock=std::chrono::steady_clock;

struct Fd {
    int value{-1};
    Fd()=default;
    Fd(const Fd&)=delete;
    Fd& operator=(const Fd&)=delete;
    ~Fd() {reset();}
    void reset(int replacement=-1) {
        if (value>=0) ::close(value);
        value=replacement;
    }
};
template<class Operation>
auto retry(Operation operation) {
    auto result=operation();
    while (result<0 && errno==EINTR) result=operation();
    return result;
}
struct Pipe {
    Fd read,write;
    bool open_input() {
        int fds[2];
#if defined(__linux__)
        if (::socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,fds)<0) return false;
#else
        if (::socketpair(AF_UNIX,SOCK_STREAM,0,fds)<0) return false;
#endif
        if (!adopt(fds)) return false;
#if defined(__APPLE__)
        int enabled=1;
        if (::setsockopt(write.value,SOL_SOCKET,SO_NOSIGPIPE,&enabled,sizeof(enabled))<0) return false;
#endif
        // Both directions use separate file descriptions. Only the parent's
        // sending end is nonblocking, and the child can only read.
        return ::shutdown(read.value,SHUT_WR)==0 &&
            retry([&]{return ::fcntl(write.value,F_SETFL,O_NONBLOCK);})==0;
    }
    bool open(bool nonblocking=true) {
        int fds[2];
#if defined(__linux__)
        if (::pipe2(fds,O_CLOEXEC)<0) return false;
#elif defined(__APPLE__) && defined(__MAC_27_0) && defined(__clang__)
        if (__builtin_available(macOS 27.0,*)) {
            if (::pipe2(fds,O_CLOEXEC)<0) return false;
        } else if (::pipe(fds)<0) return false;
#else
        if (::pipe(fds)<0) return false;
#endif
        return adopt(fds) && (!nonblocking || retry([&]{return ::fcntl(read.value,F_SETFL,O_NONBLOCK);})==0);
    }
private:
    bool adopt(const int (&fds)[2]) {
        read.reset(fds[0]);
        write.reset(fds[1]);
        // File actions replace descriptors 0 through 2. Keep the sources
        // above that range even when the caller's standard streams are closed.
        for (auto* fd:{&read,&write}) {
            if (fd->value<=STDERR_FILENO) {
                auto source=retry([&]{return ::fcntl(fd->value,F_DUPFD_CLOEXEC,STDERR_FILENO+1);});
                if (source<0) return false;
                fd->reset(source);
            } else if (retry([&]{return ::fcntl(fd->value,F_SETFD,FD_CLOEXEC);})<0) return false;
        }
        return true;
    }
};
struct SpawnActions {
    posix_spawn_file_actions_t actions;
    const int error=::posix_spawn_file_actions_init(&actions);
    ~SpawnActions() {if (!error) ::posix_spawn_file_actions_destroy(&actions);}
};
struct SpawnAttributes {
    posix_spawnattr_t attributes;
    const int error=::posix_spawnattr_init(&attributes);
    ~SpawnAttributes() {if (!error) ::posix_spawnattr_destroy(&attributes);}
};
struct Children {
    std::vector<pid_t> pids;
    std::size_t finished{};
    process_host::DeadlineCleanup batch;
    explicit Children(std::size_t count):pids(count,-1),batch(this,[](void* self) {
        static_cast<Children*>(self)->stop();
    }) {}
    Children(const Children&)=delete;
    Children& operator=(const Children&)=delete;

    void stop() {
        // Keep leaders unreaped until every stage has finished. An exited
        // leader may still have descendants holding the pipeline open.
        for (auto& pid:pids) {
            if (pid<=0) continue;
            siginfo_t info{};
            if (retry([&]{return ::waitid(P_PID,pid,&info,WEXITED|WNOHANG|WNOWAIT);})<0 && errno==ECHILD) {
                pid=-1;
                continue;
            }
            ::kill(-pid,SIGKILL);
            ::kill(pid,SIGKILL);
        }
        for (auto pid:pids) if (pid>0) retry([&]{return ::waitpid(pid,nullptr,0);});
    }
    int poll_exit(Capture& result) {
        auto held=process_host::DeadlineCleanup::guard();
        while (finished<pids.size()) {
            siginfo_t info{};
            if (::waitid(P_PID,pids[finished],&info,WEXITED|WNOHANG|WNOWAIT)<0)
                return errno==EINTR?0:-1;
            if (!info.si_pid) return 0;
            ++finished;
        }
        for (auto& pid:pids) {
            int status;
            if (retry([&]{return ::waitpid(pid,&status,0);})<0) return -1;
            pid=-1;
            if (WIFEXITED(status)) result.statuses.push_back({0,static_cast<uint8_t>(WEXITSTATUS(status)),0});
            else if (WIFSIGNALED(status)) result.statuses.push_back({1,0,static_cast<uint32_t>(WTERMSIG(status))});
            else return -1;
        }
        return 1;
    }
};

new_lang_child_status spawn_error(int error) {
    switch (error) {
    case ENOENT: case ENOTDIR: return NEW_LANG_CHILD_NOT_FOUND;
    case EACCES: case EPERM: return NEW_LANG_CHILD_PERMISSION_DENIED;
    case ENAMETOOLONG: case ELOOP: return NEW_LANG_CHILD_INVALID_PATH;
    case E2BIG: return NEW_LANG_CHILD_ARGUMENTS_TOO_LARGE;
    case ENOMEM: return NEW_LANG_CHILD_MEMORY;
    default: return NEW_LANG_CHILD_SPAWN_FAILED;
    }
}
new_lang_child_status prepare(SpawnActions& actions,SpawnAttributes& attributes,const Pipe& in,const Pipe& out,const Pipe& err) {
    if (actions.error) return spawn_error(actions.error);
    if (attributes.error) return spawn_error(attributes.error);
    auto redirect=in.read.value>=0?
        ::posix_spawn_file_actions_adddup2(&actions.actions,in.read.value,STDIN_FILENO):
        ::posix_spawn_file_actions_addopen(&actions.actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
    if (redirect) return spawn_error(redirect);
    if (auto code=::posix_spawn_file_actions_adddup2(&actions.actions,out.write.value,STDOUT_FILENO))
        return spawn_error(code);
    if (auto code=::posix_spawn_file_actions_adddup2(&actions.actions,err.write.value,STDERR_FILENO))
        return spawn_error(code);
    short flags=POSIX_SPAWN_SETPGROUP|POSIX_SPAWN_SETSIGMASK|POSIX_SPAWN_SETSIGDEF;
#if defined(__APPLE__)
    flags|=POSIX_SPAWN_CLOEXEC_DEFAULT;
#else
    if (auto code=::posix_spawn_file_actions_addclosefrom_np(&actions.actions,STDERR_FILENO+1))
        return spawn_error(code);
#endif
    sigset_t empty,defaults;
    (void)sigemptyset(&empty);
    (void)sigemptyset(&defaults);
    (void)sigaddset(&defaults,SIGPIPE);
    if (auto code=::posix_spawnattr_setsigmask(&attributes.attributes,&empty)) return spawn_error(code);
    if (auto code=::posix_spawnattr_setsigdefault(&attributes.attributes,&defaults)) return spawn_error(code);
    if (auto code=::posix_spawnattr_setpgroup(&attributes.attributes,0)) return spawn_error(code);
    if (auto code=::posix_spawnattr_setflags(&attributes.attributes,flags)) return spawn_error(code);
    return NEW_LANG_CHILD_OK;
}

new_lang_child_status collect(Fd& source,std::string& stream,const std::string& other,
                              uint64_t maximum_blob,uint64_t headroom,const OutputSink* sink,bool discard=false) {
    char buffer[8192];
    auto got=::read(source.value,buffer,sizeof(buffer));
    if (got<0) return errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR?
        NEW_LANG_CHILD_OK:NEW_LANG_CHILD_IO_FAILURE;
    if (!got) {
        source.reset();
        return NEW_LANG_CHILD_OK;
    }
    if (discard) return NEW_LANG_CHILD_OK;
    if (sink) {
        if (*sink) (*sink)({buffer,static_cast<std::size_t>(got)});
        return NEW_LANG_CHILD_OK;
    }
    auto size=stream.size()+static_cast<std::size_t>(got);
    if (size>maximum_blob) return NEW_LANG_CHILD_OUTPUT_LIMIT;
    if (std::max<std::size_t>(1,size)+std::max<std::size_t>(1,other.size())>headroom)
        return NEW_LANG_CHILD_MEMORY;
    stream.append(buffer,static_cast<std::size_t>(got));
    return NEW_LANG_CHILD_OK;
}
bool feed(Fd& destination,std::string_view& input) {
#if defined(__APPLE__)
    constexpr int flags=0; // SO_NOSIGPIPE on this socket only
#else
    constexpr int flags=MSG_NOSIGNAL;
#endif
    const auto sent=::send(destination.value,input.data(),std::min<std::size_t>(8192,input.size()),flags);
    if (sent<0) {
        if (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR) return true;
        // A consumer may intentionally stop reading before the end.
        if (errno!=EPIPE && errno!=ECONNRESET) return false;
        destination.reset();
        return true;
    }
    if (!sent) return false;
    input.remove_prefix(static_cast<std::size_t>(sent));
    if (input.empty()) destination.reset();
    return true;
}
Capture read_child(Children& children,Pipe& in,std::string_view input,Pipe& out,Pipe& err,Clock::time_point deadline,
                   uint64_t maximum_blob,uint64_t headroom,const OutputSink* sink) {
    Capture result{NEW_LANG_CHILD_OK};
    result.statuses.reserve(children.pids.size());
    while (true) {
        auto remaining=deadline-Clock::now();
        std::array<pollfd,3> pollset{{{out.read.value,POLLIN,0},{err.read.value,POLLIN,0},{in.write.value,POLLOUT,0}}};
        auto wait=std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
        if (in.write.value<0 && out.read.value<0 && err.read.value<0) {
            auto exited=children.poll_exit(result);
            if (exited>0) return result;
            if (exited<0) return {NEW_LANG_CHILD_IO_FAILURE};
            wait=std::min<int64_t>(wait,10);
        }
        // A child can close its streams before exiting. Check for completion
        // after the last timed sleep, even if it ended at the deadline.
        if (remaining<=Clock::duration::zero()) return {NEW_LANG_CHILD_TIMED_OUT};
        auto ready=::poll(pollset.data(),pollset.size(),static_cast<int>(std::min<int64_t>(wait,INT32_MAX)));
        if (ready<0 && errno!=EINTR) return {NEW_LANG_CHILD_IO_FAILURE};
        if (ready<=0) continue;
        if (pollset[2].revents && !feed(in.write,input)) return {NEW_LANG_CHILD_IO_FAILURE};
        if (pollset[0].revents) {
            auto code=collect(out.read,result.standard_output,result.standard_error,maximum_blob,headroom,sink);
            if (code!=NEW_LANG_CHILD_OK) return {code};
        }
        if (pollset[1].revents) {
            auto code=collect(err.read,result.standard_error,result.standard_output,maximum_blob,headroom,nullptr,sink!=nullptr);
            if (code!=NEW_LANG_CHILD_OK) return {code};
        }
    }
}
}

static Capture run_pipeline(std::span<const Command> commands,std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,
                            uint64_t headroom,std::string_view input,const OutputSink* sink) {
    auto stage_error=[](std::size_t index,new_lang_child_status status,uint64_t argument=0) {
        Capture result{status};
        result.stage=index;
        result.argument_index=argument;
        return result;
    };
    if (commands.empty()) return {NEW_LANG_CHILD_INVALID_PATH};
    try {
        // ARG_MAX applies to one exec, not to the sum across the pipeline.
        // Validate every stage before starting the first. The OS checks
        // environment and platform-specific per-argument costs at spawn.
        const auto maximum=::sysconf(_SC_ARG_MAX);
        for (std::size_t i=0;i<commands.size();++i) {
            const auto& command=commands[i];
            auto executable=command.executable;
            if (executable.empty() || executable.find('\0')!=executable.npos)
                return stage_error(i,NEW_LANG_CHILD_INVALID_PATH);
            if (timeout_ms==0) return {NEW_LANG_CHILD_TIMED_OUT};
            if (headroom<2) return {NEW_LANG_CHILD_MEMORY};
            auto budget=maximum>0?static_cast<std::size_t>(maximum):SIZE_MAX;
            if (executable.size()>=budget || command.count>budget-executable.size()-1)
                return stage_error(i,NEW_LANG_CHILD_ARGUMENTS_TOO_LARGE);
            budget-=executable.size()+1;
            for (std::size_t j=0;j<command.count;++j) {
                auto value=command.argument_at(command.arguments,j);
                if (value.find('\0')!=value.npos) return stage_error(i,NEW_LANG_CHILD_INVALID_ARGUMENT,j);
                if (value.size()>=budget) return stage_error(i,NEW_LANG_CHILD_ARGUMENTS_TOO_LARGE);
                budget-=value.size()+1;
            }
        }
        struct sigaction action{};
        if (::sigaction(SIGCHLD,nullptr,&action)<0) return {NEW_LANG_CHILD_IO_FAILURE};
        if (action.sa_handler!=SIG_DFL || (action.sa_flags&SA_NOCLDWAIT)) return {NEW_LANG_CHILD_UNAVAILABLE};
        Children children(commands.size());
        Pipe in,out,err;
        if (!input.empty() && !in.open_input()) return {NEW_LANG_CHILD_IO_FAILURE};
        if (!out.open() || !err.open()) return {NEW_LANG_CHILD_IO_FAILURE};
        std::vector<Pipe> links(commands.size()-1);
#if defined(__APPLE__)
        auto environment=*_NSGetEnviron();
#else
        auto environment=environ;
#endif
        const auto deadline=timeout_ms?Clock::now()+std::chrono::milliseconds(*timeout_ms):Clock::time_point::max();
        for (std::size_t i=0;i<commands.size();++i) {
            auto& source=i?links[i-1]:in;
            auto& destination=i<links.size()?links[i]:out;
            if (i<links.size() && !destination.open(false)) return stage_error(i,NEW_LANG_CHILD_IO_FAILURE);
            SpawnActions actions;
            SpawnAttributes attributes;
            if (auto status=prepare(actions,attributes,source,destination,err);status!=NEW_LANG_CHILD_OK)
                return stage_error(i,status);
            // Only this stage needs NUL-terminated copies for posix_spawn.
            const auto& command=commands[i];
            std::vector<std::string> strings;
            strings.reserve(command.count+1);
            strings.emplace_back(command.executable);
            for (std::size_t j=0;j<command.count;++j)
                strings.emplace_back(command.argument_at(command.arguments,j));
            std::vector<char*> argv;
            argv.reserve(strings.size()+1);
            for (auto& element:strings) argv.push_back(element.data());
            argv.push_back(nullptr);
            if (Clock::now()>=deadline) return {NEW_LANG_CHILD_TIMED_OUT};
#if defined(__linux__)
            // Some emulators return a child PID even for a missing executable.
            // Detect an absent path here. Never infer a launch error from exit 127.
            struct stat metadata{};
            if (::stat(argv[0],&metadata)<0 && (errno==ENOENT || errno==ENOTDIR))
                return stage_error(i,NEW_LANG_CHILD_NOT_FOUND);
            if (Clock::now()>=deadline) return {NEW_LANG_CHILD_TIMED_OUT};
#endif
            auto held=process_host::DeadlineCleanup::guard();
            pid_t pid;
            if (auto code=::posix_spawn(&pid,argv[0],&actions.actions,&attributes.attributes,argv.data(),environment))
                return stage_error(i,spawn_error(code));
            children.pids[i]=pid;
            source.read.reset();
            destination.write.reset();
        }
        err.write.reset();
        return read_child(children,in,input,out,err,deadline,maximum_blob,headroom,sink);
    } catch (const std::bad_alloc&) {return {NEW_LANG_CHILD_MEMORY};}
      catch (const std::length_error&) {return {NEW_LANG_CHILD_MEMORY};}
}
#else
static Capture run_pipeline(std::span<const Command>,std::optional<uint32_t>,uint64_t,uint64_t,std::string_view,const OutputSink*) {return {};}
#endif

Capture pipeline(std::span<const Command> commands,std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,
                 uint64_t headroom,std::string_view input) {
    return run_pipeline(commands,timeout_ms,maximum_blob,headroom,input,nullptr);
}

static Capture single(Capture result) {
    if (result.status==NEW_LANG_CHILD_OK) {
        const auto& status=result.statuses.front();
        result.signaled=status.signaled;
        result.detail=status.signaled?status.signal:status.code;
    }
    return result;
}

Capture stream(const Command& command,std::string_view input,const OutputSink& sink) {
    return single(run_pipeline({&command,1},std::nullopt,UINT64_MAX,UINT64_MAX,input,&sink));
}

Capture capture(std::string_view executable,const void* arguments,std::size_t count,ArgumentAt argument_at,
                std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,uint64_t headroom,std::string_view input) {
    Command command{executable,arguments,count,argument_at};
    return single(pipeline({&command,1},timeout_ms,maximum_blob,headroom,input));
}
}

namespace {
std::string_view view(const new_lang_blob* blob) {
    auto length=new_lang_blob_byte_length(blob);
    return length?std::string_view(reinterpret_cast<const char*>(new_lang_blob_data(blob)),length):std::string_view{};
}
std::string_view argument(const void* opaque,std::size_t index) {
    auto* list=static_cast<const new_lang_list*>(opaque);
    const new_lang_blob* blob;
    std::memcpy(&blob,new_lang_list_at(list,static_cast<int64_t>(index)),sizeof(blob));
    return view(blob);
}
void publish(const lang::child_process::Capture& result,new_lang_blob_context* context,new_lang_child_outcome* outcome) {
    *outcome={result.status,result.signaled,result.detail,0,result.argument_index,nullptr,nullptr};
    if (result.status!=NEW_LANG_CHILD_OK) return;
    auto create=[&](const std::string& bytes) {
        return new_lang_blob_from_bytes(context,reinterpret_cast<const uint8_t*>(bytes.data()),bytes.size(),0);
    };
    outcome->standard_output=create(result.standard_output);
    if (outcome->standard_output) outcome->standard_error=create(result.standard_error);
    if (!outcome->standard_error) outcome->status=NEW_LANG_CHILD_MEMORY;
}
}
extern "C" void new_lang_child_capture(const new_lang_blob* executable,const new_lang_list* arguments,
        uint32_t timeout_ms,new_lang_blob_context* context,new_lang_child_outcome* outcome) {
    new_lang_child_capture_input(executable,arguments,timeout_ms,nullptr,context,outcome);
}
extern "C" void new_lang_child_capture_input(const new_lang_blob* executable,const new_lang_list* arguments,
        uint32_t timeout_ms,const new_lang_blob* input,new_lang_blob_context* context,new_lang_child_outcome* outcome) {
    new_lang_child_capture_optional(executable,arguments,1,timeout_ms,input,context,outcome);
}
extern "C" void new_lang_child_capture_optional(const new_lang_blob* executable,const new_lang_list* arguments,
        uint32_t has_timeout,uint32_t timeout_ms,const new_lang_blob* input,new_lang_blob_context* context,
        new_lang_child_outcome* outcome) {
    const auto* domain=new_lang_blob_domain(context);
    const auto timeout=has_timeout?std::optional{timeout_ms}:std::nullopt;
    auto result=lang::child_process::capture(view(executable),arguments,new_lang_list_length(arguments),&argument,
        timeout,domain->value_limit,domain->account->limit-domain->account->live,input?view(input):std::string_view{});
    publish(result,context,outcome);
}

extern "C" int32_t new_lang_child_pipeline(const new_lang_list* commands,uint32_t timeout_ms,const new_lang_blob* input,
        new_lang_blob_context* context,new_lang_list_context* lists,const new_lang_list_descriptor* descriptor,
        new_lang_pipeline_outcome* outcome) {
    return new_lang_child_pipeline_optional(commands,1,timeout_ms,input,context,lists,descriptor,outcome);
}
extern "C" int32_t new_lang_child_pipeline_optional(const new_lang_list* commands,uint32_t has_timeout,
        uint32_t timeout_ms,const new_lang_blob* input,new_lang_blob_context* context,new_lang_list_context* lists,
        const new_lang_list_descriptor* descriptor,new_lang_pipeline_outcome* outcome) {
    using namespace lang::child_process;
    const auto timeout=has_timeout?std::optional{timeout_ms}:std::nullopt;
    *outcome={};
    if (descriptor->stride!=sizeof(Termination)) return NEW_LANG_INTERNAL;
    try {
        const auto count=new_lang_list_length(commands);
        std::vector<Command> stages;
        stages.reserve(count);
        for (uint64_t i=0;i<count;++i) {
            const new_lang_list* words;
            std::memcpy(&words,new_lang_list_at(commands,i),sizeof(words));
            auto n=new_lang_list_length(words);
            auto arg=[](const void* row,std::size_t j){return argument(row,j+1);};
            stages.push_back({n?argument(words,0):std::string_view{},words,n?n-1:0,arg});
        }
        auto* domain=new_lang_blob_domain(context);
        auto result=pipeline(stages,timeout,domain->value_limit,domain->account->limit-domain->account->live,
            input?view(input):std::string_view{});
        outcome->stage=result.stage;
        publish(result,context,&outcome->capture);
        if (outcome->capture.status==NEW_LANG_CHILD_MEMORY) return NEW_LANG_BLOB_MEMORY;
        if (result.status!=NEW_LANG_CHILD_OK) return NEW_LANG_OK;
        outcome->statuses=new_lang_list_create(lists,descriptor,
            reinterpret_cast<const uint8_t*>(result.statuses.data()),count,1);
        return outcome->statuses?NEW_LANG_OK:new_lang_list_status(lists);
    } catch (const std::bad_alloc&) {return NEW_LANG_BLOB_MEMORY;}
}
