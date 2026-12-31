#pragma once
#include "lang/files.hpp"
#include "lang/utf8.hpp"
#include "lang/process_deadline.hpp"
#include "task_cancellation.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstring>
#include <vector>

namespace lang::files::win {
struct Handle {
    HANDLE value=INVALID_HANDLE_VALUE;
    Handle()=default;
    Handle(const Handle&)=delete;
    ~Handle() {if (value!=INVALID_HANDLE_VALUE && value) CloseHandle(value);}
};
struct FileInfo {int64_t st_size{};};

inline syntrel_file_status error(DWORD code=GetLastError()) {
    switch (code) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_DRIVE:
        return SYNTREL_FILE_NOT_FOUND;
    case ERROR_ACCESS_DENIED: case ERROR_PRIVILEGE_NOT_HELD: case ERROR_WRITE_PROTECT:
    case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: return SYNTREL_FILE_PERMISSION_DENIED;
    case ERROR_INVALID_NAME: case ERROR_BAD_PATHNAME: case ERROR_FILENAME_EXCED_RANGE:
        return SYNTREL_FILE_INVALID_PATH;
    case ERROR_FILE_TOO_LARGE: return SYNTREL_FILE_TOO_LARGE;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: case ERROR_DISK_QUOTA_EXCEEDED:
        return SYNTREL_FILE_NO_SPACE;
    case ERROR_OUTOFMEMORY: case ERROR_NOT_ENOUGH_MEMORY: return SYNTREL_FILE_MEMORY;
    default: return SYNTREL_FILE_IO_FAILURE;
    }
}

// Use ordinary drive paths. Do not pass device names, network paths or
// NTFS alternate streams to CreateFileW, even when supplied as UTF-8.
inline std::wstring local_path(std::string_view path, bool directory=false) {
    if (path.empty() || path.size()>32767*4 || path.find('\0')!=path.npos) return {};
    if (!utf8::valid(path)) return {};
    std::wstring name;
    for (size_t i=0;i<path.size();i+=utf8::width(path,i)) {
        auto cp=utf8::decode_scalar(path,i);
        if (cp>0xffff) {
            cp-=0x10000;
            name.push_back(static_cast<wchar_t>(0xd800+(cp>>10)));
            cp=0xdc00+(cp&1023);
        }
        name.push_back(static_cast<wchar_t>(cp));
    }
    if (name.size()>=32767) return {};
    std::replace(name.begin(),name.end(),L'/',L'\\');
    if (name.starts_with(L"\\\\") || (!directory && name.back()==L'\\') || name.find(L':',2)!=name.npos) return {};
    DWORD size=GetFullPathNameW(name.c_str(),0,nullptr,nullptr);
    if (size<4 || size>32767) return {};
    std::wstring full(size,L'\0');
    // The sizing pass can include space for components removed by normalization.
    DWORD written=GetFullPathNameW(name.c_str(),size,full.data(),nullptr);
    if (written<3 || written>=size) return {};
    full.resize(written);
    // Keep the separator of a drive root. Regular file paths still reject
    // trailing separators, even when the file exists without one.
    if (directory) while (full.size()>3 && full.back()==L'\\') full.pop_back();
    if (full[1]!=L':' || full[2]!=L'\\' || full.find(L':',2)!=full.npos) return {};
    for (size_t pos=3;pos<full.size();) {
        auto end=full.find(L'\\',pos);
        auto part=full.substr(pos,end-pos);
        if (part.empty() || part.back()==L' ' || part.back()==L'.') return {};
        auto dot=part.find(L'.');
        if (dot!=part.npos) part.resize(dot);
        while (!part.empty() && part.back()==L' ') part.pop_back();
        for (auto& ch:part) if (ch>=L'a' && ch<=L'z') ch-=32;
        if (part==L"CON" || part==L"PRN" || part==L"AUX" || part==L"NUL" ||
            part==L"CONIN$" || part==L"CONOUT$" ||
            (part.size()==4 && (part.starts_with(L"COM") || part.starts_with(L"LPT")) &&
             std::wstring_view(L"0123456789¹²³").find(part.back())!=part.npos)) return {};
        if (end==full.npos) break;
        pos=end+1;
    }
    return full;
}

inline syntrel_file_status open_regular(std::string_view path,Handle& file,FileInfo& info) {
    auto name=local_path(path);
    if (name.empty()) return SYNTREL_FILE_INVALID_PATH;
    file.value=CreateFileW(name.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
        nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr);
    if (file.value==INVALID_HANDLE_VALUE) return error();
    if (GetFileType(file.value)!=FILE_TYPE_DISK) return SYNTREL_FILE_NOT_REGULAR;
    BY_HANDLE_FILE_INFORMATION attributes{};
    if (!GetFileInformationByHandle(file.value,&attributes)) return error();
    if (attributes.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))
        return SYNTREL_FILE_NOT_REGULAR;
    info.st_size=(uint64_t(attributes.nFileSizeHigh)<<32)|attributes.nFileSizeLow;
    return SYNTREL_FILE_OK;
}
inline bool seek(Handle& file,uint64_t offset) {
    LARGE_INTEGER at{};
    at.QuadPart=static_cast<int64_t>(offset);
    return SetFilePointerEx(file.value,at,nullptr,FILE_BEGIN);
}
inline syntrel_file_status open_stdin(Handle& file,bool& short_reads) {
    auto input=GetStdHandle(STD_INPUT_HANDLE);
    if (!input || input==INVALID_HANDLE_VALUE) return SYNTREL_FILE_UNAVAILABLE;
    HANDLE copy=nullptr;
    if (!DuplicateHandle(GetCurrentProcess(),input,GetCurrentProcess(),&copy,0,FALSE,DUPLICATE_SAME_ACCESS))
        return SYNTREL_FILE_UNAVAILABLE;
    file.value=copy;
    short_reads=GetFileType(copy)!=FILE_TYPE_DISK;
    return SYNTREL_FILE_OK;
}
inline syntrel_file_status receive(Handle& file,char* data,size_t count,DWORD& got,
        std::optional<std::chrono::steady_clock::time_point> deadline={}) {
    using namespace std::chrono;
    if (deadline) {
        if (GetFileType(file.value)!=FILE_TYPE_PIPE) return SYNTREL_FILE_UNAVAILABLE;
        for (;;) {
            DWORD available=0;
            if (!PeekNamedPipe(file.value,nullptr,0,nullptr,&available,nullptr))
                return GetLastError()==ERROR_BROKEN_PIPE?SYNTREL_FILE_OK:error();
            if (available) {count=std::min<size_t>(count,available);break;}
            if (steady_clock::now()>=*deadline) return SYNTREL_FILE_TIMED_OUT;
            Sleep(1);
        }
    }
    if (!ReadFile(file.value,data,static_cast<DWORD>(count),&got,nullptr)) {
        auto code=GetLastError();
        if (code!=ERROR_BROKEN_PIPE && code!=ERROR_HANDLE_EOF) return error(code);
        got=0;
    }
    return SYNTREL_FILE_OK;
}

// Set the DACL at creation, before writing any user data. The replacement
// is a new private file, like the POSIX 0600 payload.
struct PrivateFile {
    SECURITY_DESCRIPTOR descriptor{};
    alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE]{};
    alignas(ACL) BYTE acl[sizeof(ACL)+sizeof(ACCESS_ALLOWED_ACE)+SECURITY_MAX_SID_SIZE]{};
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES),&descriptor,FALSE};
    bool prepare() {
        Handle token;
        DWORD size=0;
        auto permissions=reinterpret_cast<ACL*>(acl);
        return OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token.value) &&
            GetTokenInformation(token.value,TokenUser,user,sizeof user,&size) &&
            InitializeSecurityDescriptor(&descriptor,SECURITY_DESCRIPTOR_REVISION) &&
            InitializeAcl(permissions,sizeof acl,ACL_REVISION) &&
            AddAccessAllowedAce(permissions,ACL_REVISION,FILE_ALL_ACCESS,reinterpret_cast<TOKEN_USER*>(user)->User.Sid) &&
            SetSecurityDescriptorDacl(&descriptor,TRUE,permissions,FALSE) &&
            SetSecurityDescriptorControl(&descriptor,SE_DACL_PROTECTED,SE_DACL_PROTECTED);
    }
};
struct Staging {
    Handle file;
    bool pending{};
    process_host::DeadlineCleanup registration;
    Staging():registration(this,[](void* self) {
        auto& stage=*static_cast<Staging*>(self);
        if (stage.pending) {
            FILE_DISPOSITION_INFO remove{TRUE};
            SetFileInformationByHandle(stage.file.value,FileDispositionInfo,&remove,sizeof remove);
        }
    }) {}
};

inline syntrel_file_status send_blocks(HANDLE file,Blocks blocks,bool sync_data,bool cancellable) {
    for (size_t i=0;i<blocks.count;++i) {
        auto bytes=blocks.at(blocks.source,i);
        while (!bytes.empty()) {
            if (cancellable && tasks::cancelled()) return SYNTREL_FILE_UNAVAILABLE;
            DWORD written=0;
            if (!WriteFile(file,bytes.data(),static_cast<DWORD>(std::min<size_t>(bytes.size(),65536)),
                           &written,nullptr)) return error();
            if (!written) return SYNTREL_FILE_IO_FAILURE;
            bytes.remove_prefix(written);
        }
    }
    if (sync_data && !FlushFileBuffers(file)) return error();
    return SYNTREL_FILE_OK;
}

inline bool same_file(const BY_HANDLE_FILE_INFORMATION& a,const BY_HANDLE_FILE_INFORMATION& b) {
    return a.dwVolumeSerialNumber==b.dwVolumeSerialNumber && a.nFileIndexHigh==b.nFileIndexHigh &&
           a.nFileIndexLow==b.nFileIndexLow;
}

inline syntrel_file_status publish(const std::wstring& name,Blocks blocks,bool sync_data,
                                   Handle* original=nullptr,bool exclusive=false) {
    const auto parent=name.substr(0,name.rfind(L'\\')+1);
    if (parent.size()==name.size()) return SYNTREL_FILE_INVALID_PATH;
    DWORD attrs=GetFileAttributesW(name.c_str());
    if (attrs!=INVALID_FILE_ATTRIBUTES) {
        if (exclusive) return SYNTREL_FILE_SIZE_CHANGED;
        if (attrs&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) return SYNTREL_FILE_NOT_REGULAR;
        if (attrs&FILE_ATTRIBUTE_READONLY) return SYNTREL_FILE_PERMISSION_DENIED;
    } else if (GetLastError()!=ERROR_FILE_NOT_FOUND) return error();
    PrivateFile security;
    if (!security.prepare()) return SYNTREL_FILE_PERMISSION_DENIED;
    static std::atomic<unsigned> serial{};
    Staging stage;
    for (unsigned attempt=0;attempt<64;++attempt) {
        auto temp=parent+L".syntrel-"+std::to_wstring(GetCurrentProcessId())+L"-"+
            std::to_wstring(++serial)+L".tmp";
        if (CompareStringOrdinal(temp.c_str(),-1,name.c_str(),-1,TRUE)==CSTR_EQUAL) continue;
        auto held=process_host::DeadlineCleanup::guard();
        stage.file.value=CreateFileW(temp.c_str(),GENERIC_WRITE|DELETE,0,&security.attributes,
                                    CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (stage.file.value!=INVALID_HANDLE_VALUE) {stage.pending=true;break;}
        auto code=GetLastError();
        if (code!=ERROR_FILE_EXISTS && code!=ERROR_ALREADY_EXISTS) return error(code);
    }
    if (!stage.pending) return SYNTREL_FILE_IO_FAILURE;
    auto sent=send_blocks(stage.file.value,blocks,sync_data,true);
    if (sent!=SYNTREL_FILE_OK) return sent;
    DWORD length=static_cast<DWORD>(name.size()*sizeof(wchar_t));
    std::vector<BYTE> storage(sizeof(FILE_RENAME_INFO)+length);
    auto* rename=reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    // FILE_RENAME_INFO starts with a DWORD flags union on Windows 10.
    // Older SDKs expose only the first BOOLEAN and its padding.
    constexpr DWORD replace_posix=1|2;
    constexpr auto extended=static_cast<FILE_INFO_BY_HANDLE_CLASS>(22); // FileRenameInfoEx
    std::memcpy(rename,&replace_posix,sizeof replace_posix);
    rename->FileNameLength=length;
    std::memcpy(rename->FileName,name.data(),length);
    if (original) {
        // Keep writes and deletion excluded while preparing the replacement.
        // A parent directory may have moved in the meantime.
        BY_HANDLE_FILE_INFORMATION before{},current{};
        Handle check;
        check.value=CreateFileW(name.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                                nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (check.value==INVALID_HANDLE_VALUE)
            return GetLastError()==ERROR_FILE_NOT_FOUND?SYNTREL_FILE_SIZE_CHANGED:error();
        if (!GetFileInformationByHandle(original->value,&before) ||
            !GetFileInformationByHandle(check.value,&current)) return error();
        if (!same_file(before,current)) return SYNTREL_FILE_SIZE_CHANGED;
        if (before.nNumberOfLinks!=1) return SYNTREL_FILE_PERMISSION_DENIED;
        // A legacy rename requires all our handles to the old file closed.
        if (!CloseHandle(original->value)) return error();
        original->value=INVALID_HANDLE_VALUE;
    }
    auto held=process_host::DeadlineCleanup::guard();
    if (tasks::cancelled()) return SYNTREL_FILE_UNAVAILABLE;
    auto bytes=static_cast<DWORD>(storage.size());
    if (exclusive) {
        std::memset(rename,0,sizeof(DWORD));
        if (!SetFileInformationByHandle(stage.file.value,FileRenameInfo,rename,bytes)) {
            const auto code=GetLastError();
            if (code==ERROR_ALREADY_EXISTS || code==ERROR_FILE_EXISTS) return SYNTREL_FILE_SIZE_CHANGED;
            return error(code);
        }
    } else if (!SetFileInformationByHandle(stage.file.value,extended,rename,bytes)) {
        auto code=GetLastError();
        if (code!=ERROR_INVALID_PARAMETER && code!=ERROR_NOT_SUPPORTED &&
            code!=ERROR_INVALID_FUNCTION && code!=ERROR_CALL_NOT_IMPLEMENTED) return error(code);
        // Older filesystems may deny replacement while a reader is open.
        // Never unlink the original or truncate it to work around that denial.
        std::memset(rename,0,sizeof(DWORD));
        rename->ReplaceIfExists=TRUE;
        if (!SetFileInformationByHandle(stage.file.value,FileRenameInfo,rename,bytes)) return error();
    }
    stage.pending=false;
    return SYNTREL_FILE_OK;
}

// Use the same lock for aliases of one file. No open handle is required
// while waiting or renaming, including on systems without FileRenameInfoEx.
struct CommitLock {
    Handle mutex;
    bool held=false;
    ~CommitLock() { if (held) ReleaseMutex(mutex.value); }
    syntrel_file_status acquire(const BY_HANDLE_FILE_INFORMATION& id) {
        auto key=L"Global\\Syntrel.commit."+std::to_wstring(id.dwVolumeSerialNumber)+L"."+
                 std::to_wstring(id.nFileIndexHigh)+L"."+std::to_wstring(id.nFileIndexLow);
        mutex.value=CreateMutexW(nullptr,FALSE,key.c_str());
        if (!mutex.value) return error();
        while (!tasks::cancelled()) {
            auto result=WaitForSingleObject(mutex.value,tasks::cancellation?2:INFINITE);
            if (result==WAIT_TIMEOUT) continue;
            if (result!=WAIT_OBJECT_0 && result!=WAIT_ABANDONED) return error();
            held=true;
            // A writer may have died partway through an append.
            return result==WAIT_ABANDONED?SYNTREL_FILE_IO_FAILURE:SYNTREL_FILE_OK;
        }
        return SYNTREL_FILE_UNAVAILABLE;
    }
};

inline bool owned(HANDLE file,PrivateFile& security) {
    alignas(SECURITY_DESCRIPTOR) BYTE buffer[sizeof(SECURITY_DESCRIPTOR)+SECURITY_MAX_SID_SIZE]{};
    DWORD size=0;
    PSID owner=nullptr;
    BOOL inherited=FALSE;
    return GetKernelObjectSecurity(file,OWNER_SECURITY_INFORMATION,buffer,sizeof buffer,&size) &&
           GetSecurityDescriptorOwner(buffer,&owner,&inherited) && owner &&
           EqualSid(owner,reinterpret_cast<TOKEN_USER*>(security.user)->User.Sid);
}

inline syntrel_file_status commit(const std::wstring& name,Blocks blocks,uint64_t size,uint64_t& remaining,
                                  uint64_t expected,std::string_view prefix,bool replace,bool remove) {
    constexpr DWORD flags=FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS;
    constexpr DWORD share=FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE;
    const bool create=!expected && !replace && prefix.empty();
    PrivateFile security;
    if ((create || replace) && !security.prepare()) return SYNTREL_FILE_PERMISSION_DENIED;
    BY_HANDLE_FILE_INFORMATION id{};
    {
        Handle probe;
        probe.value=CreateFileW(name.c_str(),FILE_READ_ATTRIBUTES,share,create?&security.attributes:nullptr,
                                create?OPEN_ALWAYS:OPEN_EXISTING,flags,nullptr);
        if (probe.value==INVALID_HANDLE_VALUE) return error();
        if (GetFileType(probe.value)!=FILE_TYPE_DISK) return SYNTREL_FILE_NOT_REGULAR;
        if (!GetFileInformationByHandle(probe.value,&id)) return error();
        if (id.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))
            return SYNTREL_FILE_NOT_REGULAR;
    }
    CommitLock lock;
    if (auto status=lock.acquire(id);status!=SYNTREL_FILE_OK) return status;
    Handle file;
    DWORD access=(remove?DELETE|READ_CONTROL:GENERIC_WRITE)|(prefix.empty()?0:GENERIC_READ);
    file.value=CreateFileW(name.c_str(),access,FILE_SHARE_READ,nullptr,OPEN_EXISTING,flags,nullptr);
    if (file.value==INVALID_HANDLE_VALUE)
        return GetLastError()==ERROR_FILE_NOT_FOUND?SYNTREL_FILE_SIZE_CHANGED:error();
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file.value,&info)) return error();
    if (info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))
        return SYNTREL_FILE_NOT_REGULAR;
    if (!same_file(id,info) || ((uint64_t{info.nFileSizeHigh}<<32)|info.nFileSizeLow)!=expected ||
        prefix.size()>expected) return SYNTREL_FILE_SIZE_CHANGED;
    if (prefix.size()>remaining-size) return SYNTREL_FILE_BUDGET;
    while (!prefix.empty()) {
        char buffer[4096];
        DWORD got=0;
        auto status=receive(file,buffer,std::min(sizeof buffer,prefix.size()),got);
        if (status!=SYNTREL_FILE_OK) return status;
        if (remaining!=UINT64_MAX) remaining-=got;
        if (!got || prefix.substr(0,got)!=std::string_view(buffer,got)) return SYNTREL_FILE_SIZE_CHANGED;
        prefix.remove_prefix(got);
    }
    if (tasks::cancelled()) return SYNTREL_FILE_UNAVAILABLE;
    if (!replace) {
        if (size>INT64_MAX-expected) return SYNTREL_FILE_TOO_LARGE;
        if (!seek(file,expected)) return error();
        if (remaining!=UINT64_MAX) remaining-=size;
        // Do not interrupt an append after its first bytes reach the log.
        return send_blocks(file.value,blocks,true,false);
    }
    if (info.nNumberOfLinks!=1 || !owned(file.value,security)) return SYNTREL_FILE_PERMISSION_DENIED;
    if (remove) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (!SetFileInformationByHandle(file.value,FileDispositionInfo,&disposition,sizeof disposition)) return error();
        return SYNTREL_FILE_OK;
    }
    if (remaining!=UINT64_MAX) remaining-=size;
    return publish(name,blocks,true,&file);
}
}
