#include "lang/child_process.hpp"
#include "lang/process_deadline.hpp"
#include <algorithm>
#include "blob_storage.hpp"
#include <map>
#include <cstring>
#ifdef _WIN32
#include "child_windows.hpp"
#endif

#if defined(LANG_LINUX_STANDALONE_CAPTURE)
#include <dirent.h>
#include <sys/syscall.h>
#include <climits>
#include <cstdlib>
#define LANG_CHILD_CAN_SPAWN 1
#elif defined(__APPLE__)
#define LANG_CHILD_CAN_SPAWN 1
#elif defined(__linux__) && defined(__GLIBC__)
#if __GLIBC_PREREQ(2,34)
#define LANG_CHILD_CAN_SPAWN 1
#endif
#endif

#if defined(LANG_CHILD_CAN_SPAWN)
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
#ifdef LANG_LINUX_STANDALONE_CAPTURE
// Static musl has no spawn closefrom action. Only a standalone launcher
// controls the whole descriptor table. Mark inherited descriptors before
// starting any threads; subsequent runtime opens use atomic CLOEXEC flags.
static bool descriptors_ready=false;
void prepare_inherited_descriptors() {
#ifdef SYS_close_range
    constexpr unsigned cloexec=1u<<2; // Linux CLOSE_RANGE_CLOEXEC
    if (::syscall(SYS_close_range,3u,UINT_MAX,cloexec)==0) {
        descriptors_ready=true;
        return;
    }
#endif
    // Older kernels may not have close_range. Do not rely on RLIMIT_NOFILE:
    // an inherited descriptor can be above a subsequently lowered limit.
    auto* directory=::opendir("/proc/self/fd");
    if (!directory) return;
    for (;;) {
        errno=0;
        auto* entry=::readdir(directory);
        if (!entry) {
            descriptors_ready=errno==0;
            break;
        }
        if (entry->d_name[0]=='.') continue;
        char* end=nullptr;
        long fd=std::strtol(entry->d_name,&end,10);
        if (errno || *end || fd<0 || fd>INT_MAX) break;
        if (fd>STDERR_FILENO && ::fcntl(static_cast<int>(fd),F_SETFD,FD_CLOEXEC)<0) break;
    }
    ::closedir(directory);
}
#endif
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

syntrel_child_status spawn_error(int error) {
    switch (error) {
    case ENOENT: case ENOTDIR: return SYNTREL_CHILD_NOT_FOUND;
    case EACCES: case EPERM: return SYNTREL_CHILD_PERMISSION_DENIED;
    case ENAMETOOLONG: case ELOOP: return SYNTREL_CHILD_INVALID_PATH;
    case E2BIG: return SYNTREL_CHILD_ARGUMENTS_TOO_LARGE;
    case ENOMEM: return SYNTREL_CHILD_MEMORY;
    default: return SYNTREL_CHILD_SPAWN_FAILED;
    }
}
syntrel_child_status prepare(SpawnActions& actions,SpawnAttributes& attributes,const Pipe& in,const Pipe& out,const Pipe& err) {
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
#elif defined(LANG_LINUX_STANDALONE_CAPTURE)
    if (!descriptors_ready) return SYNTREL_CHILD_UNAVAILABLE;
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
    return SYNTREL_CHILD_OK;
}

syntrel_child_status collect(Fd& source,std::string& stream,const std::string& other,
                              uint64_t maximum_blob,uint64_t headroom,const OutputSink* sink,bool discard=false,
                              uint64_t* remaining=nullptr,uint64_t chunk_size=8192) {
    char buffer[8192];
    auto got=::read(source.value,buffer,std::min<uint64_t>(sizeof(buffer),chunk_size));
    if (got<0) return errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR?
        SYNTREL_CHILD_OK:SYNTREL_CHILD_IO_FAILURE;
    if (!got) {
        source.reset();
        return SYNTREL_CHILD_OK;
    }
    if (remaining) {
        if (static_cast<uint64_t>(got)>*remaining) return SYNTREL_CHILD_OUTPUT_LIMIT;
        *remaining-=static_cast<uint64_t>(got);
    }
    if (discard) return SYNTREL_CHILD_OK;
    if (sink) {
        if (*sink) (*sink)({buffer,static_cast<std::size_t>(got)});
        return SYNTREL_CHILD_OK;
    }
    auto size=stream.size()+static_cast<std::size_t>(got);
    if (size>maximum_blob) return SYNTREL_CHILD_OUTPUT_LIMIT;
    if (std::max<uint64_t>(1,size)+std::max<uint64_t>(1,other.size())>headroom)
        return SYNTREL_CHILD_MEMORY;
    stream.append(buffer,static_cast<std::size_t>(got));
    return SYNTREL_CHILD_OK;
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
struct Running {
    Children children;
    Pipe in,out,err;
    Clock::time_point deadline{};
    explicit Running(std::size_t count):children(count) {}
};
struct Pull {
    uint64_t output_left,error_left;
    Clock::time_point until;
    uint64_t chunk_size=8192;
};
Capture read_child(Running& job,std::string_view& input,uint64_t maximum_blob,uint64_t headroom,
                   const OutputSink* sink,Pull* pull=nullptr) {
    auto& [children,in,out,err,deadline]=job;
    bool polled=false;
    Capture result{SYNTREL_CHILD_OK};
    if (!pull) result.statuses.reserve(children.pids.size());
    while (true) {
        auto now=Clock::now();
        auto remaining=deadline-now;
        std::array<pollfd,3> pollset{{{out.read.value,POLLIN,0},{err.read.value,POLLIN,0},{in.write.value,POLLOUT,0}}};
        auto wait=std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
        if (in.write.value<0 && out.read.value<0 && err.read.value<0) {
            auto exited=children.poll_exit(result);
            if (exited>0) return result;
            if (exited<0) return {SYNTREL_CHILD_IO_FAILURE};
            wait=std::min<int64_t>(wait,10);
        }
        // A child can close its streams before exiting. Check for completion
        // after the last timed sleep, even if it ended at the deadline.
        if (remaining<=Clock::duration::zero()) return {SYNTREL_CHILD_TIMED_OUT};
        if (pull && pull->until<=now) {
            if (polled) return result;
            wait=0;
        } else if (pull) {
            wait=std::min<int64_t>(wait,std::chrono::ceil<std::chrono::milliseconds>(pull->until-now).count());
        }
        polled=true;
        auto ready=::poll(pollset.data(),pollset.size(),static_cast<int>(std::min<int64_t>(wait,INT32_MAX)));
        if (ready<0 && errno!=EINTR) return {SYNTREL_CHILD_IO_FAILURE};
        if (ready<=0) continue;
        if (pollset[2].revents && !feed(in.write,input)) return {SYNTREL_CHILD_IO_FAILURE};
        if (pollset[0].revents) {
            auto code=collect(out.read,result.standard_output,result.standard_error,maximum_blob,headroom,sink,
                              false,pull?&pull->output_left:nullptr,pull?pull->chunk_size:8192);
            if (code!=SYNTREL_CHILD_OK) return {code};
        }
        if (pollset[1].revents) {
            auto code=collect(err.read,result.standard_error,result.standard_output,maximum_blob,headroom,nullptr,
                              sink || pull,pull?&pull->error_left:nullptr);
            if (code!=SYNTREL_CHILD_OK) return {code};
        }
        if (pull && !result.standard_output.empty()) return result;
    }
}

Capture launch(Running& job,std::span<const Command> commands,std::optional<uint32_t> timeout_ms,
               uint64_t headroom,std::string_view input) {
    auto stage_error=[](std::size_t index,syntrel_child_status status,uint64_t argument=0) {
        Capture result{status};
        result.stage=index;
        result.argument_index=argument;
        return result;
    };
    if (commands.empty()) return {SYNTREL_CHILD_INVALID_PATH};
    try {
        // ARG_MAX applies to one exec, not to the sum across the pipeline.
        // Validate every stage before starting the first. The OS checks
        // environment and platform-specific per-argument costs at spawn.
        const auto maximum=::sysconf(_SC_ARG_MAX);
        for (std::size_t i=0;i<commands.size();++i) {
            const auto& command=commands[i];
            auto executable=command.executable;
            if (executable.empty() || executable.find('\0')!=executable.npos)
                return stage_error(i,SYNTREL_CHILD_INVALID_PATH);
            if (timeout_ms==0) return {SYNTREL_CHILD_TIMED_OUT};
            if (headroom<2) return {SYNTREL_CHILD_MEMORY};
            auto budget=maximum>0?static_cast<std::size_t>(maximum):SIZE_MAX;
            if (executable.size()>=budget || command.count>budget-executable.size()-1)
                return stage_error(i,SYNTREL_CHILD_ARGUMENTS_TOO_LARGE);
            budget-=executable.size()+1;
            for (std::size_t j=0;j<command.count;++j) {
                auto value=command.argument_at(command.arguments,j);
                if (value.find('\0')!=value.npos) return stage_error(i,SYNTREL_CHILD_INVALID_ARGUMENT,j);
                if (value.size()>=budget) return stage_error(i,SYNTREL_CHILD_ARGUMENTS_TOO_LARGE);
                budget-=value.size()+1;
            }
        }
        struct sigaction action{};
        if (::sigaction(SIGCHLD,nullptr,&action)<0) return {SYNTREL_CHILD_IO_FAILURE};
        if (action.sa_handler!=SIG_DFL || (action.sa_flags&SA_NOCLDWAIT)) return {SYNTREL_CHILD_UNAVAILABLE};
        auto& [children,in,out,err,deadline]=job;
        if (!input.empty() && !in.open_input()) return {SYNTREL_CHILD_IO_FAILURE};
        if (!out.open() || !err.open()) return {SYNTREL_CHILD_IO_FAILURE};
        std::vector<Pipe> links(commands.size()-1);
#if defined(__APPLE__)
        auto environment=*_NSGetEnviron();
#else
        auto environment=environ;
#endif
        deadline=timeout_ms?Clock::now()+std::chrono::milliseconds(*timeout_ms):Clock::time_point::max();
        for (std::size_t i=0;i<commands.size();++i) {
            auto& source=i?links[i-1]:in;
            auto& destination=i<links.size()?links[i]:out;
            if (i<links.size() && !destination.open(false)) return stage_error(i,SYNTREL_CHILD_IO_FAILURE);
            SpawnActions actions;
            SpawnAttributes attributes;
            const auto& command=commands[i];
            if (auto status=prepare(actions,attributes,source,destination,command.directory && !command.discard_stderr?destination:err);status!=SYNTREL_CHILD_OK)
                return stage_error(i,status);
            if (command.directory) {
                std::string cwd(*command.directory);
                if (auto code=posix_spawn_file_actions_addchdir_np(&actions.actions,cwd.c_str()))
                    return stage_error(i,spawn_error(code));
            }
            // Only this stage needs NUL-terminated copies for posix_spawn.
            std::vector<std::string> strings;
            strings.reserve(command.count+1);
            strings.emplace_back(command.executable);
            for (std::size_t j=0;j<command.count;++j)
                strings.emplace_back(command.argument_at(command.arguments,j));
            std::vector<char*> argv;
            argv.reserve(strings.size()+1);
            for (auto& element:strings) argv.push_back(element.data());
            argv.push_back(nullptr);
            if (Clock::now()>=deadline) return {SYNTREL_CHILD_TIMED_OUT};
#if defined(__linux__)
            // Some emulators return a child PID even for a missing executable.
            // Detect an absent path here. Never infer a launch error from exit 127.
            struct stat metadata{};
            if (::stat(argv[0],&metadata)<0 && (errno==ENOENT || errno==ENOTDIR))
                return stage_error(i,SYNTREL_CHILD_NOT_FOUND);
            if (Clock::now()>=deadline) return {SYNTREL_CHILD_TIMED_OUT};
#endif
            std::vector<std::string> overrides;
            std::vector<char*> envp;
            if (!command.environment.empty()) {
                std::map<std::string_view,bool> names;
                for (auto pair:command.environment) {
                    names.emplace(pair.substr(0,pair.find('=')),true);
                    overrides.emplace_back(pair);
                }
                for (auto p=environment;p && *p;++p) {
                    std::string_view pair(*p);
                    if (!names.contains(pair.substr(0,pair.find('=')))) envp.push_back(*p);
                }
                for (auto& pair:overrides) envp.push_back(pair.data());
                envp.push_back(nullptr);
            }
            auto held=process_host::DeadlineCleanup::guard();
            pid_t pid;
            if (auto code=::posix_spawn(&pid,argv[0],&actions.actions,&attributes.attributes,argv.data(),envp.empty()?environment:envp.data()))
                return stage_error(i,spawn_error(code));
            children.pids[i]=pid;
            source.read.reset();
            destination.write.reset();
        }
        err.write.reset();
        return {SYNTREL_CHILD_OK};
    } catch (const std::bad_alloc&) {return {SYNTREL_CHILD_MEMORY};}
      catch (const std::length_error&) {return {SYNTREL_CHILD_MEMORY};}
}
}

static Capture run_pipeline(std::span<const Command> commands,std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,
                            uint64_t headroom,std::string_view input,const OutputSink* sink) {
    try {
        Running job(commands.size());
        auto started=launch(job,commands,timeout_ms,headroom,input);
        if (started.status!=SYNTREL_CHILD_OK) return started;
        return read_child(job,input,maximum_blob,headroom,sink);
    } catch (const std::bad_alloc&) {return {SYNTREL_CHILD_MEMORY};}
      catch (const std::length_error&) {return {SYNTREL_CHILD_MEMORY};}
}

struct Reader::State {
    Running job{1};
    std::string storage;
    std::string_view input;
    Pull pull;
    State(std::string bytes,uint64_t limit):storage(std::move(bytes)),input(storage),pull{limit,limit,{}} {}
};

Capture Reader::open(const Command& command,std::string input,std::optional<uint32_t> timeout_ms,uint64_t limit) {
    if (state_) return {SYNTREL_CHILD_IO_FAILURE};
    try {
        auto state=std::make_unique<State>(std::move(input),limit);
        auto result=launch(state->job,{&command,1},timeout_ms,UINT64_MAX,state->input);
        if (result.status==SYNTREL_CHILD_OK) state_=std::move(state);
        return result;
    } catch (const std::bad_alloc&) {return {SYNTREL_CHILD_MEMORY};}
}

bool Reader::fed() const {return !state_ || state_->input.empty();}
Read Reader::next(std::optional<uint32_t> wait_ms,uint64_t chunk_size) {
    if (!state_) return {Read::Kind::Failed,{},{},SYNTREL_CHILD_UNAVAILABLE};
    auto& s=*state_;
    s.pull.chunk_size=std::max<uint64_t>(1,chunk_size);
    s.pull.until=wait_ms?Clock::now()+std::chrono::milliseconds(*wait_ms):Clock::time_point::max();
    try {
        auto result=read_child(s.job,s.input,UINT64_MAX,UINT64_MAX,nullptr,&s.pull);
        if (s.input.empty() && !s.storage.empty()) {
            s.input={};
            std::string{}.swap(s.storage);
        }
        if (result.status!=SYNTREL_CHILD_OK) {
            close();
            return {Read::Kind::Failed,{},{},result.status};
        }
        if (!result.statuses.empty()) {
            close();
            return {Read::Kind::Finished,{},result.statuses.front()};
        }
        if (result.standard_output.empty()) return {Read::Kind::Pending};
        return {Read::Kind::Data,std::move(result.standard_output)};
    } catch (const std::bad_alloc&) {
        close();
        return {Read::Kind::Failed,{},{},SYNTREL_CHILD_MEMORY};
    }
}
#else
struct Reader::State {};
Capture Reader::open(const Command&,std::string,std::optional<uint32_t>,uint64_t) {return {};}
bool Reader::fed() const {return true;}
Read Reader::next(std::optional<uint32_t>,uint64_t) {return {Read::Kind::Failed,{},{},SYNTREL_CHILD_UNAVAILABLE};}
#ifdef _WIN32
static Capture run_pipeline(std::span<const Command> commands,std::optional<uint32_t> timeout,uint64_t limit,
                            uint64_t headroom,std::string_view input,const OutputSink* sink) {
    try {return win::capture(commands,timeout,limit,headroom,input,sink);}
    catch (const std::bad_alloc&) {return {SYNTREL_CHILD_MEMORY};}
    catch (const std::length_error&) {return {SYNTREL_CHILD_MEMORY};}
    catch (const std::system_error&) {return {SYNTREL_CHILD_IO_FAILURE};}
}
#else
static Capture run_pipeline(std::span<const Command>,std::optional<uint32_t>,uint64_t,uint64_t,std::string_view,const OutputSink*) {return {};}
#endif
#endif

struct Registry {
    struct Entry {
        Reader reader;
        std::shared_ptr<void> input_charge;
    };
    std::map<uint64_t,Entry> entries;
    uint64_t next=1;
};
Reply start(Context& ctx,const Command& cmd,std::string_view input,std::optional<uint32_t> timeout,
            uint64_t limit,std::shared_ptr<void> charge) {
    try {
        if (!ctx) ctx=std::make_shared<Registry>();
        if (!ctx->next) return {SYNTREL_CHILD_UNAVAILABLE};
        std::string owned(input);
        auto token=ctx->next++;
        auto it=ctx->entries.try_emplace(token).first;
        auto& entry=it->second;
        entry.input_charge=std::move(charge);
        auto result=entry.reader.open(cmd,std::move(owned),timeout,limit);
        if (result.status==SYNTREL_CHILD_OK) return {0,token};
        ctx->entries.erase(it);
        return {static_cast<uint64_t>(result.status),result.argument_index};
    } catch (const std::bad_alloc&) {return {SYNTREL_CHILD_MEMORY};}
}
Reply pull(Context& ctx,uint64_t token,std::optional<uint32_t> wait,uint64_t size) {
    if (!ctx) return {};
    auto it=ctx->entries.find(token);
    if (it==ctx->entries.end()) return {};
    auto& entry=it->second;
    auto event=entry.reader.next(wait,size);
    if (entry.reader.fed()) entry.input_charge.reset();
    if (event.kind==Read::Kind::Pending) return {12};
    if (event.kind==Read::Kind::Data) return {0,0,std::move(event.bytes)};
    ctx->entries.erase(it);
    if (event.kind==Read::Kind::Failed) return {static_cast<uint64_t>(event.error)};
    return event.exit.signaled?Reply{14,event.exit.signal}:Reply{13,event.exit.code};
}
void release(Context& ctx,uint64_t token) {
    if (ctx) ctx->entries.erase(token);
}

Reader::Reader()=default;
Reader::~Reader()=default;
void Reader::close() {state_.reset();}

Capture pipeline(std::span<const Command> commands,std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,
                 uint64_t headroom,std::string_view input) {
    return run_pipeline(commands,timeout_ms,maximum_blob,headroom,input,nullptr);
}

static Capture single(Capture result) {
    if (result.status==SYNTREL_CHILD_OK) {
        const auto& status=result.statuses.front();
        result.signaled=status.signaled;
        result.detail=status.signaled?status.signal:status.code;
    }
    return result;
}

Capture stream(const Command& command,std::string_view input,const OutputSink& sink) {
    return single(run_pipeline({&command,1},std::nullopt,UINT64_MAX,UINT64_MAX,input,&sink));
}

// An explicit shell has one merged pipe. Retain the requested suffix while
// draining all output, including after the retained buffer becomes full.
Capture shell(std::string_view command,std::string_view directory,std::optional<uint32_t> timeout,
              uint64_t tail_bytes,uint64_t maximum_blob,uint64_t headroom,std::string_view input,
              const void* environment,std::size_t count,ArgumentAt at,bool discard_stderr) {
    if (directory.empty() || directory.find('\0')!=directory.npos) return {SYNTREL_CHILD_INVALID_PATH};
    if (command.find('\0')!=command.npos) return {SYNTREL_CHILD_INVALID_ARGUMENT};
    const std::string_view args[]{"-c",command};
    Command stage{"/bin/sh",args,2,[](const void* a,std::size_t i) {
        return static_cast<const std::string_view*>(a)[i];
    },directory};
    struct Overflow {syntrel_child_status code;};
    try {
        if (count>4096) return {SYNTREL_CHILD_ARGUMENTS_TOO_LARGE};
        std::vector<std::string_view> entries;
        std::map<std::string,std::size_t> names;
        std::size_t remaining=1048576;
        for (std::size_t i=0;i<count;++i) {
            auto pair=at(environment,i);
            if (pair.size()>remaining) return {SYNTREL_CHILD_ARGUMENTS_TOO_LARGE};
            remaining-=pair.size();
            auto split=pair.find('=');
            auto invalid=[&] {
                Capture error{SYNTREL_CHILD_INVALID_ARGUMENT};
                error.argument_index=i;
                return error;
            };
            if (!split || split==pair.npos || pair.find('\0')!=pair.npos) return invalid();
            std::string name(pair.substr(0,split));
            for (auto& ch:name) {
                if (!(ch>='a' && ch<='z') && !(ch>='A' && ch<='Z') &&
                    !(ch>='0' && ch<='9') && ch!='_') return invalid();
#ifdef _WIN32
                if (ch>='a' && ch<='z') ch-=32;
#endif
            }
            if (!names.emplace(std::move(name),i).second) return invalid();
            entries.push_back(pair);
        }
        stage.environment=entries;
        stage.discard_stderr=discard_stderr;
        std::string retained;
        std::size_t first=0;
        OutputSink sink=[&](std::string_view data) {
            if (!tail_bytes) return;
            auto n=std::min<uint64_t>(tail_bytes,uint64_t(retained.size())+data.size());
            if (n>maximum_blob) throw Overflow{SYNTREL_CHILD_OUTPUT_LIMIT};
            if (n>=headroom) throw Overflow{SYNTREL_CHILD_MEMORY};
            auto add=static_cast<std::size_t>(n-retained.size());
            retained.append(data.data(),add);
            data.remove_prefix(add);
            if (data.empty()) return;
            if (data.size()>=retained.size()) {
                retained.assign(data.substr(data.size()-retained.size()));
                first=0;
                return;
            }
            auto chunk=std::min(retained.size()-first,data.size());
            std::memcpy(retained.data()+first,data.data(),chunk);
            std::memcpy(retained.data(),data.data()+chunk,data.size()-chunk);
            first=(first+data.size())%retained.size();
        };
        auto result=single(run_pipeline({&stage,1},timeout,maximum_blob,headroom,input,&sink));
        if (result.status==SYNTREL_CHILD_OK) {
            std::rotate(retained.begin(),retained.begin()+first,retained.end());
            result.standard_output=std::move(retained);
        }
        return result;
    } catch (const Overflow& e) {return {e.code};}
      catch (const std::bad_alloc&) {return {SYNTREL_CHILD_MEMORY};}
      catch (const std::length_error&) {return {SYNTREL_CHILD_MEMORY};}
}

Capture capture(std::string_view executable,const void* arguments,std::size_t count,ArgumentAt argument_at,
                std::optional<uint32_t> timeout_ms,uint64_t maximum_blob,uint64_t headroom,std::string_view input) {
    Command command{executable,arguments,count,argument_at};
    return single(pipeline({&command,1},timeout_ms,maximum_blob,headroom,input));
}
}

namespace {
std::string_view view(const syntrel_blob* blob) {
    auto length=syntrel_blob_byte_length(blob);
    return length?std::string_view(reinterpret_cast<const char*>(syntrel_blob_data(blob)),static_cast<std::size_t>(length)):std::string_view{};
}
std::string_view argument(const void* opaque,std::size_t index) {
    auto* list=static_cast<const syntrel_list*>(opaque);
    const syntrel_blob* blob;
    std::memcpy(&blob,syntrel_list_at(list,static_cast<int64_t>(index)),sizeof(blob));
    return view(blob);
}
void publish(const lang::child_process::Capture& result,syntrel_blob_context* context,syntrel_child_outcome* outcome) {
    *outcome={static_cast<uint32_t>(result.status),result.signaled,result.detail,0,result.argument_index,nullptr,nullptr};
    if (result.status!=SYNTREL_CHILD_OK) return;
    auto create=[&](const std::string& bytes) {
        return syntrel_blob_from_bytes(context,reinterpret_cast<const uint8_t*>(bytes.data()),bytes.size(),0);
    };
    outcome->standard_output=create(result.standard_output);
    if (outcome->standard_output) outcome->standard_error=create(result.standard_error);
    if (!outcome->standard_error) outcome->status=SYNTREL_CHILD_MEMORY;
}
}
extern "C" void syntrel_child_shell_options(const syntrel_blob* command,const syntrel_blob* directory,
        uint32_t has_timeout,uint32_t timeout_ms,uint64_t tail_bytes,const syntrel_blob* input,
        const syntrel_list* environment,uint32_t discard_stderr,syntrel_blob_context* context,syntrel_child_outcome* outcome) {
    const auto* domain=syntrel_blob_domain(context);
    auto result=lang::child_process::shell(view(command),view(directory),has_timeout?std::optional{timeout_ms}:std::nullopt,
        tail_bytes,domain->value_limit,domain->account->limit-domain->account->live,input?view(input):std::string_view{},
        environment,syntrel_list_length(environment),&argument,discard_stderr!=0);
    publish(result,context,outcome);
}
extern "C" void syntrel_child_shell_env(const syntrel_blob* command,const syntrel_blob* directory,
        uint32_t has_timeout,uint32_t timeout_ms,uint64_t tail_bytes,const syntrel_blob* input,
        const syntrel_list* environment,syntrel_blob_context* context,syntrel_child_outcome* outcome) {
    const auto* domain=syntrel_blob_domain(context);
    auto result=lang::child_process::shell(view(command),view(directory),has_timeout?std::optional{timeout_ms}:std::nullopt,
        tail_bytes,domain->value_limit,domain->account->limit-domain->account->live,input?view(input):std::string_view{},
        environment,syntrel_list_length(environment),&argument);
    publish(result,context,outcome);
}
extern "C" void syntrel_child_shell(const syntrel_blob* command,const syntrel_blob* directory,
        uint32_t has_timeout,uint32_t timeout_ms,uint64_t tail_bytes,const syntrel_blob* input,
        syntrel_blob_context* context,syntrel_child_outcome* outcome) {
    const auto* domain=syntrel_blob_domain(context);
    auto result=lang::child_process::shell(view(command),view(directory),has_timeout?std::optional{timeout_ms}:std::nullopt,
        tail_bytes,domain->value_limit,domain->account->limit-domain->account->live,input?view(input):std::string_view{});
    publish(result,context,outcome);
}
extern "C" void syntrel_child_capture(const syntrel_blob* executable,const syntrel_list* arguments,
        uint32_t timeout_ms,syntrel_blob_context* context,syntrel_child_outcome* outcome) {
    syntrel_child_capture_input(executable,arguments,timeout_ms,nullptr,context,outcome);
}
extern "C" void syntrel_child_capture_input(const syntrel_blob* executable,const syntrel_list* arguments,
        uint32_t timeout_ms,const syntrel_blob* input,syntrel_blob_context* context,syntrel_child_outcome* outcome) {
    syntrel_child_capture_optional(executable,arguments,1,timeout_ms,input,context,outcome);
}
extern "C" void syntrel_child_capture_optional(const syntrel_blob* executable,const syntrel_list* arguments,
        uint32_t has_timeout,uint32_t timeout_ms,const syntrel_blob* input,syntrel_blob_context* context,
        syntrel_child_outcome* outcome) {
    syntrel_child_capture_bounded(executable,arguments,has_timeout,timeout_ms,UINT64_MAX,input,context,outcome);
}
extern "C" void syntrel_child_capture_bounded(const syntrel_blob* executable,const syntrel_list* arguments,
        uint32_t has_timeout,uint32_t timeout_ms,uint64_t max_output_bytes,const syntrel_blob* input,syntrel_blob_context* context,
        syntrel_child_outcome* outcome) {
    const auto* domain=syntrel_blob_domain(context);
    const auto timeout=has_timeout?std::optional{timeout_ms}:std::nullopt;
    auto result=lang::child_process::capture(view(executable),arguments,syntrel_list_length(arguments),&argument,
        timeout,std::min<uint64_t>(max_output_bytes,domain->value_limit),domain->account->limit-domain->account->live,input?view(input):std::string_view{});
    publish(result,context,outcome);
}

extern "C" int32_t syntrel_child_pipeline(const syntrel_list* commands,uint32_t timeout_ms,const syntrel_blob* input,
        syntrel_blob_context* context,syntrel_list_context* lists,const syntrel_list_descriptor* descriptor,
        syntrel_pipeline_outcome* outcome) {
    return syntrel_child_pipeline_optional(commands,1,timeout_ms,input,context,lists,descriptor,outcome);
}
extern "C" int32_t syntrel_child_pipeline_optional(const syntrel_list* commands,uint32_t has_timeout,
        uint32_t timeout_ms,const syntrel_blob* input,syntrel_blob_context* context,syntrel_list_context* lists,
        const syntrel_list_descriptor* descriptor,syntrel_pipeline_outcome* outcome) {
    return syntrel_child_pipeline_bounded(commands,has_timeout,timeout_ms,UINT64_MAX,input,context,lists,descriptor,outcome);
}
extern "C" int32_t syntrel_child_pipeline_bounded(const syntrel_list* commands,uint32_t has_timeout,
        uint32_t timeout_ms,uint64_t max_output_bytes,const syntrel_blob* input,syntrel_blob_context* context,syntrel_list_context* lists,
        const syntrel_list_descriptor* descriptor,syntrel_pipeline_outcome* outcome) {
    using namespace lang::child_process;
    const auto timeout=has_timeout?std::optional{timeout_ms}:std::nullopt;
    *outcome={};
    if (descriptor->stride!=sizeof(Termination)) return SYNTREL_INTERNAL;
    try {
        const auto count=syntrel_list_length(commands);
        std::vector<Command> stages;
        stages.reserve(count);
        for (uint64_t i=0;i<count;++i) {
            const syntrel_list* words;
            std::memcpy(&words,syntrel_list_at(commands,i),sizeof(words));
            auto n=syntrel_list_length(words);
            auto arg=[](const void* row,std::size_t j){return argument(row,j+1);};
            stages.push_back({n?argument(words,0):std::string_view{},words,n?static_cast<std::size_t>(n-1):0,arg});
        }
        auto* domain=syntrel_blob_domain(context);
        auto result=pipeline(stages,timeout,std::min<uint64_t>(max_output_bytes,domain->value_limit),domain->account->limit-domain->account->live,
            input?view(input):std::string_view{});
        outcome->stage=result.stage;
        publish(result,context,&outcome->capture);
        if (outcome->capture.status==SYNTREL_CHILD_MEMORY) return SYNTREL_BLOB_MEMORY;
        if (result.status!=SYNTREL_CHILD_OK) return SYNTREL_OK;
        outcome->statuses=syntrel_list_create(lists,descriptor,
            reinterpret_cast<const uint8_t*>(result.statuses.data()),count,1);
        return outcome->statuses?SYNTREL_OK:syntrel_list_status(lists);
    } catch (const std::bad_alloc&) {return SYNTREL_BLOB_MEMORY;}
}

extern "C" uint64_t syntrel_child_start(syntrel_blob_context* c,const syntrel_blob* path,const syntrel_list* args,
        uint32_t timed,uint32_t ms,const syntrel_blob* input,uint64_t limit,uint64_t* detail) {
    *detail=0;
    try {
        auto bytes=view(input);
        auto* account=syntrel_blob_domain(c)->account;
        std::shared_ptr<void> charge;
        if (auto n=bytes.size()) {
            if (n>account->limit-account->live) return SYNTREL_CHILD_MEMORY;
            account->live+=n;
            account->peak=std::max(account->peak,account->live);
            charge={account,[n](syntrel_payload_account* owner){owner->live-=n;}};
        }
        auto reply=lang::child_process::start(lang::detail::children(c),
            {view(path),args,syntrel_list_length(args),argument},bytes,timed?std::optional{ms}:std::nullopt,
            limit,std::move(charge));
        *detail=reply.value;
        return reply.status;
    } catch (const std::bad_alloc&) {return SYNTREL_CHILD_MEMORY;}
}
extern "C" syntrel_blob* syntrel_child_pull(syntrel_blob_context* c,uint64_t token,uint32_t timed,uint32_t ms,
        uint64_t* status,uint64_t* detail) {
    auto reply=lang::child_process::pull(lang::detail::children(c),token,timed?std::optional{ms}:std::nullopt,
                                        syntrel_blob_domain(c)->value_limit);
    *status=reply.status;
    *detail=reply.value;
    if (reply.status==SYNTREL_CHILD_MEMORY) return lang::detail::fail_blob(c,SYNTREL_BLOB_MEMORY);
    return lang::detail::adopt_blob(c,std::move(reply.bytes));
}
extern "C" void syntrel_child_release(syntrel_blob_context* c,uint64_t token) {
    lang::child_process::release(lang::detail::children(c),token);
}
