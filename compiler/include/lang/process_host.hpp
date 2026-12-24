#pragma once
#include "lang/execution_limits.hpp"
#include "lang/process_abi.h"
#include "lang/utf8.hpp"
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <string>
#include <string_view>
#include <vector>
#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#endif

namespace lang::process_host {
struct Arguments {
    enum class Failure { None, List, Text, Utf8 };
    Failure failure{};
    std::size_t index{},length{},invalid_byte{};
    std::size_t wire_bytes{};
};
// Called with user arguments only; arg pointers are valid OS C strings.
// Pure preflight before allocating either typed values or packed wire bytes.
inline Arguments validate_argv(int count,char* const* argv,ExecutionLimits limits) {
    if (count<0 || static_cast<std::size_t>(count)>limits.list_elements ||
        limits.list_live_bytes<list_logical_header_charge ||
        static_cast<std::size_t>(count)>(limits.list_live_bytes-list_logical_header_charge)/list_logical_slot_base_charge)
        return {Arguments::Failure::List};
    std::size_t total=0,wire=8;
    for (int i=0;i<count;++i) {
        std::size_t length=0;
        while (length<=limits.blob_bytes && argv[i][length]) ++length;
        auto charge=std::max<std::size_t>(1,length);
        if (length>limits.blob_bytes || charge>limits.blob_live_bytes-total ||
            wire>SIZE_MAX-8 || length>SIZE_MAX-wire-8)
            return {Arguments::Failure::Text,static_cast<std::size_t>(i),length};
        if (auto invalid=utf8::scan({argv[i],length}).error)
            return {Arguments::Failure::Utf8,static_cast<std::size_t>(i),length,*invalid};
        total+=charge;
        wire+=8+length;
    }
    return {Arguments::Failure::None,0,0,0,wire};
}
inline std::string argument_message(const Arguments& validation) {
    switch (validation.failure) {
    case Arguments::Failure::List:return "command line exceeds List budget";
    case Arguments::Failure::Text:return "command line exceeds Text budget";
    case Arguments::Failure::Utf8:return "command-line argument is not valid UTF-8 at byte "+std::to_string(validation.invalid_byte);
    default:return {};
    }
}
inline const char* argument_code(const Arguments& v) {return v.failure==Arguments::Failure::Utf8?"E_ARGUMENT":"E_LIMIT";}
inline std::string argument_location(const Arguments& v) {return "<argument "+std::to_string(v.index+1)+">";}
inline std::vector<uint8_t> pack_argv(int count,char* const* argv,const Arguments& valid) {
    // Only after successful bounded preflight; canonical little-endian wire.
    std::vector<uint8_t> bytes;
    bytes.reserve(valid.wire_bytes);
    auto append_length=[&](uint64_t n) {for (unsigned i=0;i<8;++i) bytes.push_back(static_cast<uint8_t>(n>>(8*i)));};
    append_length(static_cast<uint64_t>(count));
    for (int i=0;i<count;++i) {
        std::string_view text(argv[i]);
        append_length(text.size());
        bytes.insert(bytes.end(),text.begin(),text.end());
    }
    return bytes;
}
inline int32_t console_write(void*,uint32_t stream,const uint8_t* data,uint64_t size,uint64_t* written) {
    *written=0;
    if (stream!=NEW_LANG_CONSOLE_STDOUT && stream!=NEW_LANG_CONSOLE_STDERR) return 1;
    const int fd=stream==NEW_LANG_CONSOLE_STDERR?2:1;
    unsigned interrupted=0;
    while (*written<size) {
        auto count=std::min<uint64_t>(size-*written,64*1024);
#ifdef _WIN32
        auto n=::_write(fd,data+*written,static_cast<unsigned>(count));
#else
        auto n=::write(fd,data+*written,static_cast<size_t>(count));
#endif
        if (n>0) {*written+=static_cast<uint64_t>(n);interrupted=0;}
        else if (n<0 && errno==EINTR && interrupted++<64) continue;
        else return 1;
    }
    return 0;
}
inline bool prepare_console() {
#ifdef _WIN32
    (void)::_setmode(1,_O_BINARY);
    (void)::_setmode(2,_O_BINARY);
    return true;
#else
    return std::signal(SIGPIPE,SIG_IGN)!=SIG_ERR;
#endif
}
inline std::string err_message(std::string_view type,std::string_view variant,
                               bool console_failed,uint64_t written) {
    std::string out="entry returned Err(";
    // A script union already qualifies each diagnostic with its source type.
    if (type=="<errors>") out+=variant;
    else {
        out+=type;
        if (!variant.empty()) {out+=".";out+=variant;}
    }
    if (console_failed) out+="(written = "+std::to_string(written)+")";
    return out+")";
}
}
