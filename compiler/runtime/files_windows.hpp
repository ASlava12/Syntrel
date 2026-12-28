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
inline std::wstring local_path(std::string_view path) {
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
    if (name.starts_with(L"\\\\") || name.back()==L'\\' || name.find(L':',2)!=name.npos) return {};
    DWORD size=GetFullPathNameW(name.c_str(),0,nullptr,nullptr);
    if (size<4 || size>32767) return {};
    std::wstring full(size,L'\0');
    if (GetFullPathNameW(name.c_str(),size,full.data(),nullptr)!=size-1) return {};
    full.pop_back();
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

inline syntrel_file_status publish(const std::wstring& name,Blocks blocks,bool sync_data) {
    const auto parent=name.substr(0,name.rfind(L'\\')+1);
    if (parent.size()==name.size()) return SYNTREL_FILE_INVALID_PATH;
    DWORD attrs=GetFileAttributesW(name.c_str());
    if (attrs!=INVALID_FILE_ATTRIBUTES) {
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
    for (size_t i=0;i<blocks.count;++i) {
        auto bytes=blocks.at(blocks.source,i);
        while (!bytes.empty()) {
            if (tasks::cancelled()) return SYNTREL_FILE_UNAVAILABLE;
            DWORD written=0;
            if (!WriteFile(stage.file.value,bytes.data(),static_cast<DWORD>(std::min<size_t>(bytes.size(),65536)),
                           &written,nullptr)) return error();
            if (!written) return SYNTREL_FILE_IO_FAILURE;
            bytes.remove_prefix(written);
        }
    }
    if (sync_data && !FlushFileBuffers(stage.file.value)) return error();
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
    auto held=process_host::DeadlineCleanup::guard();
    if (tasks::cancelled()) return SYNTREL_FILE_UNAVAILABLE;
    auto bytes=static_cast<DWORD>(storage.size());
    if (!SetFileInformationByHandle(stage.file.value,extended,rename,bytes)) {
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
}
