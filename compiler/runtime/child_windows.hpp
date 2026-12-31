#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <thread>
#include <stdexcept>
#include <utility>

namespace lang::child_process::win {
struct Handle {
    HANDLE value{};
    Handle()=default;
    Handle(const Handle&)=delete;
    Handle& operator=(const Handle&)=delete;
    ~Handle() { reset(); }
    void reset(HANDLE next=nullptr) {
        if (value) CloseHandle(value);
        value=next;
    }
};
struct Pipe {
    Handle read,write;
    bool open(DWORD capacity=0) {
        SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE};
        return CreatePipe(&read.value,&write.value,&sa,capacity)!=0;
    }
};
struct Attributes {
    LPPROC_THREAD_ATTRIBUTE_LIST value{};
    ~Attributes() {
        if (value) {
            DeleteProcThreadAttributeList(value);
            HeapFree(GetProcessHeap(),0,value);
        }
    }
    bool init(HANDLE (&handles)[3],bool merged) {
        SIZE_T size=0;
        InitializeProcThreadAttributeList(nullptr,1,0,&size);
        auto p=static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(),0,size));
        if (!p) return false;
        if (!InitializeProcThreadAttributeList(p,1,0,&size)) {
            HeapFree(GetProcessHeap(),0,p);
            return false;
        }
        value=p;
        return UpdateProcThreadAttribute(value,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,handles,merged?2*sizeof(HANDLE):sizeof(handles),nullptr,nullptr)!=0;
    }
};
static std::wstring wide(std::string_view text) {
    if (text.empty() || text.size()>INT_MAX) return {};
    auto n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),static_cast<int>(text.size()),nullptr,0);
    std::wstring result(n,L'\0');
    if (n) MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),static_cast<int>(text.size()),result.data(),n);
    return result;
}
// Quote one CRT argument. Only backslashes preceding a quote or the end
// of the argument are doubled. No shell or PATH lookup is involved.
static void quote(std::wstring& line,const std::wstring& arg) {
    line+=L" \"";
    std::size_t slashes=0;
    for (auto c:arg) {
        if (c==L'\\') {++slashes;continue;}
        line.append(c==L'"'?2*slashes+1:slashes,L'\\');
        slashes=0;
        line+=c;
    }
    line.append(2*slashes,L'\\');
    line+=L'"';
}
struct Stage {
    std::wstring path,line,directory,environment;
    Handle process,thread;
    bool finished=false;
};
static Capture error(std::size_t stage,syntrel_child_status code,std::size_t arg=0) {
    Capture result{code};
    result.stage=stage;
    result.argument_index=arg;
    return result;
}
static syntrel_child_status spawn_error(DWORD code) {
    switch (code) {
        case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return SYNTREL_CHILD_NOT_FOUND;
        case ERROR_ACCESS_DENIED: case ERROR_ELEVATION_REQUIRED: return SYNTREL_CHILD_PERMISSION_DENIED;
        case ERROR_INVALID_NAME: return SYNTREL_CHILD_INVALID_PATH;
        case ERROR_FILENAME_EXCED_RANGE: return SYNTREL_CHILD_ARGUMENTS_TOO_LARGE;
        default: return SYNTREL_CHILD_SPAWN_FAILED;
    }
}
static syntrel_child_status drain(Handle& pipe,std::string& data,const std::string& other,
                                  uint64_t limit,uint64_t headroom,const OutputSink* sink,
                                  bool discard,bool& progress) {
    if (!pipe.value) return SYNTREL_CHILD_OK;
    char bytes[16384];
    DWORD ready=0,got=0;
    if (!PeekNamedPipe(pipe.value,nullptr,0,nullptr,&ready,nullptr)) {
        if (GetLastError()!=ERROR_BROKEN_PIPE) return SYNTREL_CHILD_IO_FAILURE;
        pipe.reset();
        return SYNTREL_CHILD_OK;
    }
    if (!ready) return SYNTREL_CHILD_OK;
    if (!ReadFile(pipe.value,bytes,std::min<DWORD>(sizeof(bytes),ready),&got,nullptr))
        return SYNTREL_CHILD_IO_FAILURE;
    progress=true;
    if (discard) return SYNTREL_CHILD_OK;
    if (sink) {
        if (*sink) (*sink)({bytes,got});
        return SYNTREL_CHILD_OK;
    }
    if (got>limit-data.size()) return SYNTREL_CHILD_OUTPUT_LIMIT;
    if (data.size()+uint64_t(got)+std::max<uint64_t>(1,other.size())>headroom) return SYNTREL_CHILD_MEMORY;
    data.append(bytes,got);
    return SYNTREL_CHILD_OK;
}

// Build a sorted double-NUL-terminated block without changing the parent.
static bool environment_block(const Command& command,std::wstring& result) {
    if (command.environment.empty()) return true;
    auto less=[](const std::wstring& a,const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(),-1,b.c_str(),-1,TRUE)==CSTR_LESS_THAN;
    };
    std::map<std::wstring,std::wstring,decltype(less)> entries(less);
    auto inherited=GetEnvironmentStringsW();
    if (!inherited) return false;
    std::unique_ptr<wchar_t,decltype(&FreeEnvironmentStringsW)> guard(inherited,&FreeEnvironmentStringsW);
    for (auto p=inherited;*p;p+=std::wcslen(p)+1) {
        std::wstring pair(p);
        auto split=pair.find(L'=',1); // retain drive-specific entries such as =C:
        if (split!=pair.npos) entries[pair.substr(0,split)]=pair;
    }
    for (auto item:command.environment) {
        auto pair=wide(item);
        if (pair.empty()) return false;
        entries[pair.substr(0,pair.find(L'='))]=pair;
    }
    for (const auto& entry:entries) {
        result+=entry.second;
        result.push_back(L'\0');
    }
    result.push_back(L'\0');
    return true;
}

static Capture capture(std::span<const Command> commands,std::optional<uint32_t> timeout,
                       uint64_t limit,uint64_t headroom,std::string_view input,const OutputSink* sink) {
    if (commands.empty()) return {SYNTREL_CHILD_INVALID_PATH};
    const auto began=GetTickCount64();
    auto expired=[&] {return timeout && GetTickCount64()-began>=*timeout;};
    std::vector<Stage> stages(commands.size());
    for (std::size_t i=0;i<commands.size();++i) {
        auto& stage=stages[i];
        const auto& cmd=commands[i];
        if (cmd.executable.empty() || cmd.executable.find_first_of("\"\0",0,2)!=std::string_view::npos)
            return error(i,SYNTREL_CHILD_INVALID_PATH);
        if (expired()) return {SYNTREL_CHILD_TIMED_OUT};
        if (headroom<2) return {SYNTREL_CHILD_MEMORY};
        if (cmd.executable.size()>4*32767 || cmd.count>32767) return error(i,SYNTREL_CHILD_ARGUMENTS_TOO_LARGE);
        if (cmd.directory) {
            wchar_t system[MAX_PATH+1];
            auto size=GetSystemDirectoryW(system,MAX_PATH+1);
            if (!size || size>MAX_PATH) return error(i,SYNTREL_CHILD_UNAVAILABLE);
            stage.path=std::wstring(system,size)+L"\\cmd.exe";
            stage.directory=wide(*cmd.directory);
            if (!environment_block(cmd,stage.environment)) return error(i,SYNTREL_CHILD_SPAWN_FAILED);
            if (stage.directory.empty()) return error(i,SYNTREL_CHILD_INVALID_PATH);
            const auto script=cmd.argument_at(cmd.arguments,1);
            if (script.size()>4*8191) return error(i,SYNTREL_CHILD_ARGUMENTS_TOO_LARGE);
            stage.line=L"\""+stage.path+L"\" /D /S /C \""+wide(script)+L"\"";
            if (stage.line.size()>8191) return error(i,SYNTREL_CHILD_ARGUMENTS_TOO_LARGE);
            continue;
        }
        const auto path=wide(cmd.executable);
        auto n=GetFullPathNameW(path.c_str(),0,nullptr,nullptr);
        if (!n || path.empty()) return error(i,SYNTREL_CHILD_INVALID_PATH);
        stage.path.resize(n);
        auto actual=GetFullPathNameW(path.c_str(),n,stage.path.data(),nullptr);
        if (!actual || actual>=n) return error(i,SYNTREL_CHILD_INVALID_PATH);
        stage.path.resize(actual);
        stage.line=L"\""+path+L"\"";
        for (std::size_t j=0;j<cmd.count;++j) {
            auto arg=cmd.argument_at(cmd.arguments,j);
            if (arg.find('\0')!=arg.npos) return error(i,SYNTREL_CHILD_INVALID_ARGUMENT,j);
            if (arg.size()>4*32767) return error(i,SYNTREL_CHILD_ARGUMENTS_TOO_LARGE);
            auto text=wide(arg);
            if (text.empty() && !arg.empty()) return error(i,SYNTREL_CHILD_INVALID_ARGUMENT,j);
            quote(stage.line,text);
            if (stage.line.size()>=32767) return error(i,SYNTREL_CHILD_ARGUMENTS_TOO_LARGE);
        }
    }
    Pipe in,out,err;
    std::vector<Pipe> links(commands.size()-1);
    if (!in.open() || !out.open(65536) || !err.open(65536)) return {SYNTREL_CHILD_IO_FAILURE};
    for (auto& link:links) if (!link.open()) return {SYNTREL_CHILD_IO_FAILURE};
    // Close the job before joining a potentially blocked writer on every
    // return path. No child outside this job inherits a pipeline handle.
    std::atomic<bool> write_error{};
    std::thread writer;
    struct Join {std::thread& t; ~Join(){if (t.joinable()) t.join();}} join{writer};
    Handle job;
    job.reset(CreateJobObjectW(nullptr,nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION policy{};
    policy.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.value || !SetInformationJobObject(job.value,JobObjectExtendedLimitInformation,&policy,sizeof(policy)))
        return {SYNTREL_CHILD_SPAWN_FAILED};
    for (std::size_t i=0;i<stages.size();++i) {
        if (expired()) return {SYNTREL_CHILD_TIMED_OUT};
        auto& stage=stages[i];
        HANDLE handles[]={i?links[i-1].read.value:in.read.value,
                          i<links.size()?links[i].write.value:out.write.value,err.write.value};
        Attributes attributes;
        const bool merge=!stage.directory.empty() && !commands[i].discard_stderr;
        if (!attributes.init(handles,merge)) return error(i,SYNTREL_CHILD_SPAWN_FAILED);
        STARTUPINFOEXW info{};
        info.StartupInfo.cb=sizeof(info);
        info.StartupInfo.dwFlags=STARTF_USESTDHANDLES;
        info.StartupInfo.hStdInput=handles[0];
        info.StartupInfo.hStdOutput=handles[1];
        info.StartupInfo.hStdError=merge?handles[1]:handles[2];
        info.lpAttributeList=attributes.value;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(stage.path.c_str(),stage.line.data(),nullptr,nullptr,TRUE,
                CREATE_SUSPENDED|CREATE_NO_WINDOW|EXTENDED_STARTUPINFO_PRESENT|CREATE_UNICODE_ENVIRONMENT,
                stage.environment.empty()?nullptr:stage.environment.data(),
                stage.directory.empty()?nullptr:stage.directory.c_str(),&info.StartupInfo,&pi))
            return error(i,spawn_error(GetLastError()));
        stage.process.reset(pi.hProcess);
        stage.thread.reset(pi.hThread);
        if (!AssignProcessToJobObject(job.value,pi.hProcess)) {
            TerminateProcess(pi.hProcess,1);
            return error(i,SYNTREL_CHILD_SPAWN_FAILED);
        }
    }
    in.read.reset();
    out.write.reset();
    err.write.reset();
    links.clear();
    for (auto& stage:stages) {
        if (ResumeThread(stage.thread.value)==DWORD(-1)) return {SYNTREL_CHILD_SPAWN_FAILED};
        stage.thread.reset();
    }
    if (input.empty()) in.write.reset();
    else writer=std::thread([&] {
        while (!input.empty()) {
            DWORD sent=0;
            if (!WriteFile(in.write.value,input.data(),static_cast<DWORD>(std::min<std::size_t>(input.size(),16384)),&sent,nullptr)) {
                if (GetLastError()!=ERROR_BROKEN_PIPE && GetLastError()!=ERROR_NO_DATA) write_error=true;
                break;
            }
            if (!sent) {write_error=true;break;}
            input.remove_prefix(sent);
        }
        in.write.reset();
    });
    Capture result{SYNTREL_CHILD_OK};
    result.statuses.resize(stages.size());
    auto active=stages.size();
    unsigned yields=0;
    while (active || out.read.value || err.read.value) {
        if (expired()) return {SYNTREL_CHILD_TIMED_OUT};
        if (write_error) return {SYNTREL_CHILD_IO_FAILURE};
        bool progress=false;
        auto code=drain(out.read,result.standard_output,result.standard_error,limit,headroom,sink,false,progress);
        if (code!=SYNTREL_CHILD_OK) return {code};
        code=drain(err.read,result.standard_error,result.standard_output,limit,headroom,nullptr,sink!=nullptr,progress);
        if (code!=SYNTREL_CHILD_OK) return {code};
        for (std::size_t i=0;i<stages.size();++i) {
            auto& stage=stages[i];
            if (stage.finished) continue;
            auto wait=WaitForSingleObject(stage.process.value,0);
            if (wait==WAIT_TIMEOUT) continue;
            DWORD exit=0;
            if (wait!=WAIT_OBJECT_0 || !GetExitCodeProcess(stage.process.value,&exit)) return {SYNTREL_CHILD_IO_FAILURE};
            // The public ABI cannot represent wider status codes. Never
            // turn an exception or exit 256 into a successful exit.
            if (exit>255) return {SYNTREL_CHILD_IO_FAILURE};
            result.statuses[i].code=static_cast<uint8_t>(exit);
            stage.finished=true;
            --active;
        }
        // A producer blocked on a full pipe needs a chance to refill it.
        // Avoid paying a Windows timer tick at every buffer boundary while
        // still sleeping promptly for genuinely idle commands.
        if (progress) yields=8;
        else if (active || out.read.value || err.read.value) {
            if (yields) {
                --yields;
                SwitchToThread();
            } else Sleep(1);
        }
    }
    return result;
}
}
