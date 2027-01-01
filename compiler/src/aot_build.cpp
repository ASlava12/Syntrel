#include "aot_build.hpp"
#include "lang/call_trace.hpp"
#include "lang/component.hpp"
#include "lang/child_process.hpp"
#include <cstdlib>
#if defined(__APPLE__)
#include <crt_externs.h>
#include <sys/utsname.h>
#elif defined(__linux__)
#include <sys/utsname.h>
#include <unistd.h>
#endif
#include "lang/bundle_abi.h"
#include "source_project.hpp"
#include <llvm/Support/SHA256.h>
#include <utility>
#include "component_internal.hpp"
#include "native_call.hpp"
#include "object_targets.hpp"
#include "mobile.hpp"
#include <llvm/Object/ArchiveWriter.h>
#include <llvm/Object/Archive.h>
#include <algorithm>
#include <llvm/Support/raw_ostream.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/Allocator.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/StringSaver.h>
#include <llvm/TargetParser/Triple.h>
#include <cerrno>
#include <cstdio>
#if defined(LANG_SESSION_LLD) || defined(__linux__)
#include "report_pipe.hpp"
#endif
#if defined(__linux__)
#include <sys/syscall.h>
#include <sys/mman.h>
#endif
#include <filesystem>
#include <set>
#include <fstream>
#include <iostream>

namespace lang {
namespace {
namespace fs=std::filesystem;
class TemporaryLink {
    fs::path directory_;
public:
    explicit TemporaryLink(const fs::path& parent) {
        llvm::SmallString<256> directory;
        if (auto ec=llvm::sys::fs::createUniqueDirectory((parent/".syntrel-link").string(),directory))
            throw Diagnostic("E_IO","cannot create temporary link directory: "+ec.message());
        directory_=directory.str().str();
    }
    TemporaryLink(const TemporaryLink&)=delete;
    ~TemporaryLink() {
        std::error_code ec;
        fs::remove_all(directory_,ec);
        if (ec) std::cerr<<"error[E_IO]: cannot clean temporary link directory: "<<ec.message()<<'\n';
    }
    fs::path path(const char* name) const {return directory_/name;}
};
#ifdef __APPLE__
const std::string& apple_sdk() {
    // Resolve only when linking. Running the interpreter or JIT needs no Xcode.
    static const std::string root=[] {
        std::string path;
        if (const char* configured=std::getenv("SDKROOT");configured && *configured)
            path=configured;
        else {
            constexpr std::string_view args[]{"--sdk","macosx","--show-sdk-path"};
            auto sdk=child_process::capture("/usr/bin/xcrun",args,std::size(args),
                [](const void* input,std::size_t i){return static_cast<const std::string_view*>(input)[i];},
                15000,16384,32768);
            if (sdk.status!=SYNTREL_CHILD_OK || sdk.signaled || sdk.detail)
                throw Diagnostic("E_TOOLCHAIN","cannot locate macOS SDK using xcrun. Install Command Line Tools or set SDKROOT");
            path=std::move(sdk.standard_output);
            while (!path.empty() && (path.back()=='\n' || path.back()=='\r')) path.pop_back();
        }
        std::error_code ec;
        if (path.find('\0')!=path.npos || !fs::path(path).is_absolute() || !fs::is_directory(path,ec))
            throw Diagnostic("E_TOOLCHAIN","expected an absolute macOS SDK directory, got '"+path+"'");
        return path;
    }();
    return root;
}
#endif
#ifdef LANG_INSTALLED_SDK
const fs::path& sdk_root() {
    static const auto root=[] {
        static int anchor;
        std::error_code ec;
        auto path=fs::canonical(llvm::sys::fs::getMainExecutable("syntrel",&anchor),ec);
        if (ec || path.parent_path().filename()!="bin")
            throw Diagnostic("E_TOOLCHAIN","cannot locate SDK relative to bin/syntrel");
        return path.parent_path().parent_path();
    }();
    return root;
}
#endif
void require_file(const std::string& path) {
    std::error_code ec;
    if (!fs::is_regular_file(path,ec)) throw Diagnostic("E_TOOLCHAIN","missing host toolchain component: "+path);
}
fs::path output_path(ProcessSource source,const std::string& destination) {
    std::error_code ec;
    auto output=fs::absolute(destination,ec);
    if (ec || destination.empty()) throw Diagnostic("E_IO","invalid native output path");
    auto protect=[&](std::string_view file) {
        if (!file.empty() && (file==destination || fs::equivalent(fs::path(file),output,ec)))
            throw Diagnostic("E_IO","native output must differ from source path '"+std::string(file)+"'");
    };
    protect(source.file);
    for (const auto& file:source.dependencies) protect(file.file);
    if (fs::is_directory(output,ec)) throw Diagnostic("E_IO","native output is a directory");
    auto parent=output.parent_path();
    if (!fs::is_directory(parent,ec)) throw Diagnostic("E_IO","native output directory does not exist");
    return output;
}
// Keep a single temporary linker input regardless of the number of bodies.
void write_session_archive(const ProcessObject& artifact,llvm::raw_ostream& out) {
    std::vector<llvm::NewArchiveMember> members;
    std::vector<std::string> names;
    names.reserve(artifact.units.size()+1);
    auto add=[&](const std::vector<uint8_t>& bytes) {
        names.push_back("f"+std::to_string(names.size())+".o");
        auto& member=members.emplace_back();
        member.MemberName=names.back();
        member.Buf=llvm::MemoryBuffer::getMemBuffer(
            llvm::StringRef(reinterpret_cast<const char*>(bytes.data()),bytes.size()),names.back(),false);
    };
    add(artifact.object);
    for (const auto& unit:artifact.units) add(unit->bytes);
    using Archive=llvm::object::Archive;
    auto format=llvm::Triple(artifact.target).isOSDarwin()?Archive::K_DARWIN:Archive::K_GNU;
    auto error=llvm::writeArchiveToStream(out,members,llvm::SymtabWritingMode::NormalSymtab,format,true,false);
    if (error) throw Diagnostic("E_LINK",llvm::toString(std::move(error)));
}

#if defined(LANG_SESSION_LLD) || defined(__linux__)
using detail::LinkDescriptor;
#endif
#ifdef LANG_SESSION_LLD
#ifdef LANG_LINK_DEPENDENCIES
using detail::ReportPipe;
std::set<std::string> archive_members(const std::vector<std::string>& archives,std::size_t count) {
    std::set<std::string> names;
    for (std::size_t i=0;i<=count;++i) names.insert("f"+std::to_string(i)+".o");
    for (const auto& path:archives) {
        auto buffer=llvm::MemoryBuffer::getFile(path,false,false);
        if (!buffer) return {};
        auto archive=llvm::object::Archive::create((*buffer)->getMemBufferRef());
        if (!archive) {llvm::consumeError(archive.takeError());return {};}
        if ((*archive)->isThin()) return {};
        llvm::Error error=llvm::Error::success();
        for (auto& child:(*archive)->children(error)) {
            auto name=child.getName();
            if (!name) {llvm::consumeError(name.takeError());llvm::consumeError(std::move(error));return {};}
            names.insert(name->str());
        }
        if (error) {llvm::consumeError(std::move(error));return {};}
    }
    return names;
}
#endif
// The compiler keeps its own stdin. Only the driver and its linker see
// the read end as fd 0. Keep the parent read end until the writer stops
// so a failing driver cannot terminate the compiler with SIGPIPE.
int link_from_pipe(const std::string& driver,llvm::ArrayRef<llvm::StringRef> args,
                   llvm::ArrayRef<char> bytes,std::string& failure) {
    LinkDescriptor reader,writer;
    int ends[2];
    if (::pipe(ends)!=0) throw Diagnostic("E_IO","cannot create session linker pipe");
    reader.fd=ends[0];
    writer.fd=ends[1];
    if (::fcntl(writer.fd,F_SETFD,FD_CLOEXEC)<0 || ::fcntl(writer.fd,F_SETFL,O_NONBLOCK)<0)
        throw Diagnostic("E_IO","cannot configure session linker pipe");
    const auto path="/dev/fd/"+std::to_string(reader.fd);
    std::size_t written=0;
    std::jthread feed([&](std::stop_token stop) {
        while (written<bytes.size() && !stop.stop_requested()) {
            auto n=::write(writer.fd,bytes.data()+written,std::min<std::size_t>(bytes.size()-written,65536));
            if (n>0) {written+=n;continue;}
            if (n<0 && errno==EINTR) continue;
            if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) {
                pollfd pending{writer.fd,POLLOUT,0};
                if (::poll(&pending,1,50)>=0 || errno==EINTR) continue;
            }
            break;
        }
        ::close(writer.fd);
        writer.fd=-1;
    });
    auto result=llvm::sys::ExecuteAndWait(driver,args,std::nullopt,
        {llvm::StringRef(path),std::nullopt,std::nullopt},120,0,&failure);
    feed.request_stop();
    feed.join();
    if (!result && written!=bytes.size()) throw Diagnostic("E_IO","incomplete linker pipe transfer");
    return result;
}
#endif
std::optional<std::uint64_t> measured_size(const fs::path& path) {
    std::error_code ec;
    auto size=fs::file_size(path,ec);
    if (ec) return {};
    return size;
}
std::vector<std::string> openbsd_driver(const llvm::Triple& target) {
    const char* root=std::getenv("OPENBSD_SYSROOT");
    if (!root || !*root)
        throw Diagnostic("E_TOOLCHAIN","set OPENBSD_SYSROOT to an OpenBSD amd64 sysroot");
    const auto usr=fs::path(root)/"usr";
    for (auto unit:{"include/stdio.h","include/c++/v1/vector","lib/rcrt0.o","lib/crtbegin.o",
                    "lib/crtend.o","lib/libc.a","lib/libc++.a","lib/libc++abi.a",
                    "lib/libcompiler_rt.a","lib/libpthread.a","lib/libm.a"}) {
        std::error_code ec;
        if (!fs::is_regular_file(usr/unit,ec))
            throw Diagnostic("E_TOOLCHAIN","OPENBSD_SYSROOT does not provide "+(usr/unit).string());
    }
    auto clang=llvm::sys::findProgramByName("clang++");
    auto lld=llvm::sys::findProgramByName("ld.lld");
    if (!clang || !lld)
        throw Diagnostic("E_TOOLCHAIN","OpenBSD cross-build requires clang++ and ld.lld on PATH");
    return {*clang,"--target="+target.str(),"--sysroot="+std::string(root),"--ld-path="+*lld,
            "-isystem",(usr/"include/c++/v1").string()};
}

// The target toolchain supplies libc, the C++ library and the linker.
void link_cross(const ProcessObject& artifact,const fs::path& output,bool timed,bool profile) {
    llvm::Triple target(artifact.target);
    std::string triple,cpu;
    const bool macos=target.isMacOSX() && target.isOSBinFormatMachO();
    const bool windows=target.isOSWindows() && target.isWindowsGNUEnvironment();
    const bool openbsd=target.isOSOpenBSD() && target.getArch()==llvm::Triple::x86_64;
    const bool android=target.isOSLinux() && target.isAndroid();
    if (windows) {
        switch (target.getArch()) {
        case llvm::Triple::x86: triple="x86-windows-gnu"; break;
        case llvm::Triple::x86_64: triple="x86_64-windows-gnu"; break;
        case llvm::Triple::aarch64: triple="aarch64-windows-gnu"; break;
        default: throw Diagnostic("E_TARGET","unsupported Windows architecture: "+artifact.target);
        }
    } else if (!macos && !openbsd && !target.isOSLinux()) {
        throw Diagnostic("E_TARGET","unsupported executable target: "+artifact.target);
    } else if (!macos && !android && !openbsd) switch (target.getArch()) {
    case llvm::Triple::x86: triple="x86-linux-musl"; break;
    case llvm::Triple::systemz: triple="s390x-linux-musl"; break;
    case llvm::Triple::ppc64: triple="powerpc64-linux-musl"; break;
    case llvm::Triple::mips64: triple="mips64-linux-muslabi64"; break;
    case llvm::Triple::mips64el: triple="mips64el-linux-muslabi64"; break;
    case llvm::Triple::riscv64: triple="riscv64-linux-musl"; break;
    case llvm::Triple::loongarch64: triple="loongarch64-linux-musl"; break;
    case llvm::Triple::ppc64le: triple="powerpc64le-linux-musl"; break;
    case llvm::Triple::mips: triple="mips-linux-musleabi"; cpu="mips32r2"; break;
    case llvm::Triple::mipsel: triple="mipsel-linux-musleabi"; cpu="mips32r2"; break;
    case llvm::Triple::arm: triple="arm-linux-musleabihf"; cpu="generic+v7a+vfp3d16-neon-d32"; break;
    case llvm::Triple::aarch64: triple="aarch64-linux-musl"; break;
    case llvm::Triple::x86_64: triple="x86_64-linux-musl"; break;
    default: throw Diagnostic("E_TARGET","unsupported Linux architecture: "+artifact.target);
    }
    const bool linux_capture=artifact.capture_runtime && target.isOSLinux() && !android;
    if (!macos && artifact.capture_runtime && !linux_capture)
        throw Diagnostic("E_TARGET","process capture cross-build requires Linux or macOS");
    std::vector<std::string> args;
    if (macos) {
#ifdef __APPLE__
        args={"/usr/bin/clang++","-target",artifact.target,"-isysroot",apple_sdk(),
              "-Wl,-dead_strip","-Wl,-adhoc_codesign"};
#else
        throw Diagnostic("E_TOOLCHAIN","macOS cross-build requires a Mac with Command Line Tools");
#endif
    } else if (openbsd) {
        args=openbsd_driver(target);
    } else if (android) {
        args={detail::android_driver(target),"-D_FILE_OFFSET_BITS=64"};
    } else {
        auto zig=llvm::sys::findProgramByName("zig");
        if (!zig) throw Diagnostic("E_TOOLCHAIN","cross-build requires zig on PATH");
        args={*zig,"c++","-target",triple};
    }
#ifdef LANG_INSTALLED_SDK
    const auto kit=sdk_root()/"share/syntrel/compiler";
#else
    const fs::path kit=LANG_PORTABLE_ROOT;
#endif
    TemporaryLink temp(output.parent_path());
    const auto object=temp.path("program.o"),linked=temp.path(windows?"program.exe":"program");
    std::ofstream out(object,std::ios::binary);
    out.write(reinterpret_cast<const char*>(artifact.object.data()),static_cast<std::streamsize>(artifact.object.size()));
    out.close();
    if (!out) throw Diagnostic("E_IO","cannot write temporary process object");
    args.insert(args.end(),{"-std=c++20","-Os","-I"+(kit/"include").string(),object.string()});
    if (!macos) args.insert(args.end(),{"-static","-ffunction-sections","-fdata-sections","-Wl,--gc-sections","-s"});
    // Avoid fixed load addresses for static x64 programs under translation.
    if (windows) args.emplace_back("-municode");
    else if (!macos && !openbsd && !android && target.getArch()==llvm::Triple::x86_64) args.insert(args.end(),{"-fPIE","-pie"});
    // sequence.hpp uses a per-lane comparison mask, not a scalar bool.
    if (target.getArch()==llvm::Triple::ppc64 || target.getArch()==llvm::Triple::ppc64le)
        args.emplace_back("-faltivec-src-compat=gcc");
    if (!cpu.empty()) args.push_back("-mcpu="+cpu);
    if (linux_capture) args.emplace_back("-DLANG_LINUX_STANDALONE_CAPTURE");
    if (timed) args.emplace_back("-DLANG_TIMED_LAUNCHER");
    auto source=[&](const char* unit) {
        auto path=(kit/"runtime"/unit).string();
        require_file(path);
        args.push_back(std::move(path));
    };
    source("process_main.cpp");
    source("process_runner.cpp");
    if (profile) source("process_cost.cpp");
    source("call_trace.cpp");
    if (artifact.float_runtime) { source("float.cpp"); source("float_power.cpp"); source("float_text.cpp"); }
    if (artifact.capture_runtime) source("child_process.cpp");
    if (artifact.io_runtime) source("console.cpp");
    if (artifact.task_runtime) source("tasks.cpp");
    if (artifact.bigint_runtime) source("bigint.cpp");
    if (artifact.blob_runtime || artifact.files_runtime) source("blob.cpp");
    if (artifact.list_runtime) { source("list.cpp"); source("list_wire.cpp"); }
    if (artifact.files_runtime) {
        source("files.cpp");
        source("file_tasks.cpp");
        if (windows) args.emplace_back("-ladvapi32");
        if (!windows || artifact.tcp_runtime) source("tcp.cpp");
        if (windows && artifact.tcp_runtime) args.emplace_back("-lws2_32");
    }
    if (openbsd) args.insert(args.end(),{"-lc++abi","-lpthread"});
    args.insert(args.end(),{"-o",linked.string()});
    std::vector<llvm::StringRef> refs(args.begin(),args.end());
    std::string failure;
    // On a cold cache the toolchain may emit megabytes of libc++ warnings.
    // Keep successful builds quiet and retain the failing command's diagnostics.
    auto log=temp.path("toolchain.log").string();
    auto status=llvm::sys::ExecuteAndWait(args.front(),refs,std::nullopt,
        {std::nullopt,std::nullopt,llvm::StringRef(log)},0,0,&failure);
    if (status) {
        std::ifstream messages(log,std::ios::binary);
        if (measured_size(log).value_or(0)>16384) messages.seekg(-16384,std::ios::end);
        if (messages.peek()!=std::char_traits<char>::eof()) std::cerr<<messages.rdbuf();
        throw Diagnostic("E_LINK","cross-link failed for "+artifact.target+
            " (status "+std::to_string(status)+")"+(failure.empty()?"":": "+failure));
    }
    std::error_code ec;
    fs::rename(linked,output,ec);
    if (ec) throw Diagnostic("E_IO","cannot publish executable: "+ec.message());
}
void link_plan9(const VerifiedModule& module,const NativeOptions& options,const fs::path& output) {
    const auto& root=module.entrypoint();
    const auto& limits=options.process_limits;
    if (!root.parameters.empty() || (root.result!=Type::unit() &&
        root.result!=Type::distinct("ExitStatus",Type::natural(8))) ||
        limits.wall_ms || limits.output_timeout_ms || limits.trace_calls)
        throw Diagnostic("E_TARGET","Plan 9 requires a parameterless Unit or ExitStatus entry without timers or tracing");
    const auto artifact=emit_object(module,root.name,options);
    const auto& entry=artifact.entry;
    if (entry.args_bytes || entry.result_bytes!=1 || entry.float_runtime || entry.task_runtime ||
        entry.files_runtime || entry.capture_runtime || entry.tcp_runtime ||
        std::string_view(detail::native_entry_symbol(entry))!="syntrel_entry")
        throw Diagnostic("E_TARGET","Plan 9 requires a self-contained fixed-width entry");

    const auto arch=llvm::Triple(artifact.target).getArch();
    const bool wide=arch==llvm::Triple::x86_64;
    const bool arm=arch==llvm::Triple::arm;
    const unsigned magic=wide?0x8a97:arm?0x647:0x1eb;
    const unsigned pc=wide?0x200028:0x1020;
    TemporaryLink temp(output.parent_path());
#ifdef LANG_INSTALLED_SDK
    const auto kit=sdk_root()/"share/syntrel/compiler";
#else
    const fs::path kit=LANG_PORTABLE_ROOT;
#endif
    const auto runtime=(kit/"runtime/plan9.c").string();
    require_file(runtime);
    auto run=[](std::vector<std::string> args) {
        auto tool=llvm::sys::findProgramByName(args.front());
        if (!tool) throw Diagnostic("E_TOOLCHAIN","Plan 9 requires "+args.front()+" on PATH");
        std::vector<llvm::StringRef> refs(args.begin(),args.end());
        if (llvm::sys::ExecuteAndWait(*tool,refs))
            throw Diagnostic("E_LINK","Plan 9 build failed in "+args.front());
    };
    const auto object=temp.path("entry.o"),start=temp.path("start.o"),script=temp.path("layout.ld");
    std::ofstream obj(object,std::ios::binary);
    obj.write(reinterpret_cast<const char*>(artifact.object.data()),artifact.object.size());
    obj.close();
    if (!obj) throw Diagnostic("E_IO","cannot write Plan 9 object");
    run({"clang","--target="+artifact.target,"-ffreestanding","-fno-pic","-fno-stack-protector",
        "-Os","-I"+(kit/"include").string(),"-DSYN_STEPS="+std::to_string(limits.steps)+"ULL",
        "-DSYN_DEPTH="+std::to_string(limits.call_depth)+"ULL","-c",runtime,"-o",start.string()});
    // One read-only segment. Reject mutable state instead of placing it in text.
    std::ofstream layout(script);
    layout<<"ENTRY(_start)\nSECTIONS { . = "<<pc<<"; .start : { *(.start) }\n"
          <<".text : { *(.text .text.*) *(.rodata .rodata.*) }\n"
          <<".state : { *(.data .data.* .bss .bss.* COMMON) }\n"
          <<"/DISCARD/ : { *(.ARM.exidx* .ARM.extab* .eh_frame*) }\n"
          <<"ASSERT(_start == "<<pc<<", \"invalid Plan 9 start\")\n"
          <<"ASSERT(SIZEOF(.state) == 0, \"unsupported mutable state\") }\n";
    layout.close();
    if (!layout) throw Diagnostic("E_IO","cannot write Plan 9 link script");
    const auto text=temp.path("text"),linked=temp.path("program");
    run({"ld.lld","--oformat=binary","-T",script.string(),start.string(),object.string(),"-o",text.string()});
    const auto size=measured_size(text).value_or(0);
    if (!size || size>INT32_MAX-pc) throw Diagnostic("E_LINK","invalid Plan 9 text size");
    std::ifstream input(text,std::ios::binary);
    std::ofstream out(linked,std::ios::binary);
    auto word=[&](std::uint32_t value) {
        for (int shift=24;shift>=0;shift-=8) out.put(static_cast<char>(value>>shift));
    };
    word(magic); word(size); word(0); word(0); word(0); word(pc); word(0); word(0);
    if (wide) { word(0); word(pc); }
    out<<input.rdbuf();
    out.close();
    if (!out || measured_size(linked)!=size+(wide?40:32))
        throw Diagnostic("E_IO","cannot write Plan 9 executable");
    std::error_code ec;
    fs::permissions(linked,fs::perms::owner_exec,fs::perm_options::add,ec);
    if (!ec) fs::rename(linked,output,ec);
    if (ec) throw Diagnostic("E_IO","cannot publish Plan 9 executable: "+ec.message());
}
void link_artifact(const ProcessObject& artifact,const fs::path& output,
                   std::vector<const char*> symbols={},const char* launcher=LANG_PROCESS_LAUNCHER,ExecutableSession* session=nullptr,
                   bool trace_image=false) {
    std::string driver=LANG_PROCESS_LINKER;
    std::vector<std::string> archives;
    const bool shared=symbols.size()!=0;
    const bool timed_image=shared && std::string_view(launcher)==LANG_TIMED_LAUNCHER;
    // Bundle entries may also reference the per-thread stack query.
    archives.emplace_back(launcher);
    if (timed_image) symbols.push_back(SYNTREL_BUNDLE_TIMED_SYMBOL);
    if (trace_image) symbols.push_back(detail::trace_exchange_symbol);
    if (artifact.capture_runtime) archives.emplace_back(LANG_PROCESS_CAPTURE);
    if (artifact.list_runtime) archives.emplace_back(LANG_PROCESS_LIST);
    if (artifact.files_runtime) archives.emplace_back(LANG_PROCESS_FILES);
    if (artifact.task_runtime) archives.emplace_back(LANG_PROCESS_TASKS);
    if (artifact.blob_runtime) archives.emplace_back(LANG_PROCESS_BLOB);
    if (artifact.bigint_runtime) archives.emplace_back(LANG_PROCESS_BIGINT);
    if (artifact.io_runtime) archives.emplace_back(LANG_PROCESS_CONSOLE);
    if (artifact.float_runtime) archives.emplace_back(LANG_PROCESS_FLOAT);
#ifdef LANG_INSTALLED_SDK
    for (auto& name:archives) name=(sdk_root()/"lib"/"syntrel"/name).string();
#endif
    require_file(driver);
    for (const auto& archive:archives) require_file(archive);
    TemporaryLink temp(output.parent_path());
    auto object=temp.path(artifact.units.empty()?"program.o":"program.a");
    auto linked=temp.path("program");
    const bool split=!artifact.units.empty();
    std::string_view transport="file";
#ifdef LANG_SESSION_LLD
    llvm::SmallVector<char,0> archive;
#ifdef LANG_INSTALLED_SDK
    const auto lld=(sdk_root()/"libexec"/"syntrel"/LANG_SESSION_LLD).string();
    std::error_code probe;
    const bool piped=split && fs::is_regular_file(lld,probe);
#else
    const std::string lld=LANG_SESSION_LLD;
    const bool piped=split;
#endif
#elif defined(__linux__)
    LinkDescriptor memory;
#endif
    if (split) {
#ifdef LANG_SESSION_LLD
        if (piped) {
            require_file(lld);
            llvm::raw_svector_ostream stream(archive);
            write_session_archive(artifact,stream);
            if (session) session->link.archive_bytes=archive.size();
            object="/dev/stdin";
            transport="pipe";
        } else
#endif
        {
#if defined(__linux__) && defined(SYS_memfd_create) && defined(MFD_CLOEXEC)
            memory.fd=static_cast<int>(::syscall(SYS_memfd_create,"syntrel-session",MFD_CLOEXEC));
            if (memory.fd>=0) {
                auto path=fs::path("/proc")/std::to_string(::getpid())/"fd"/std::to_string(memory.fd);
                if (::access(path.c_str(),R_OK)==0) {
                    object=path;
                    transport="memfd";
                }
            }
#endif
            std::error_code ec;
            llvm::raw_fd_ostream stream(object.string(),ec,llvm::sys::fs::OF_None);
            if (ec) throw Diagnostic("E_IO","cannot open temporary archive: "+ec.message());
            write_session_archive(artifact,stream);
            if (session) session->link.archive_bytes=stream.tell();
            stream.close();
            auto failure=stream.error();
            stream.clear_error();
            if (failure) throw Diagnostic("E_IO","cannot write temporary archive: "+failure.message());
        }
    } else {
        std::ofstream out(object,std::ios::binary|std::ios::trunc);
        if (!out) throw Diagnostic("E_IO","cannot open temporary native object");
        out.write(reinterpret_cast<const char*>(artifact.object.data()),static_cast<std::streamsize>(artifact.object.size()));
        out.close();
        if (!out) throw Diagnostic("E_IO","cannot write temporary native object");
    }
    std::vector<std::string> arguments{driver};
#ifdef LANG_SESSION_LLD
    if (piped) arguments.emplace_back("--ld-path="+lld);
#endif
    // Standalone launchers have explicit roots. Shared components also
    // expose entry points looked up by name, so keep their export policy.
    if (!shared) {
#if defined(__APPLE__)
        arguments.emplace_back("-Wl,-dead_strip");
#elif defined(__linux__)
        arguments.emplace_back("-Wl,--gc-sections");
#endif
    }
    // Match the compiler's configured C++ runtime and relevant toolchain
    // flags. Tokenization is only of build-time configuration, never
    // source strings, output paths, or a shell command.
    llvm::BumpPtrAllocator allocator;
    llvm::StringSaver saver(allocator);
    llvm::SmallVector<const char*,16> configured;
    llvm::cl::TokenizeGNUCommandLine(LANG_PROCESS_LINK_FLAGS,saver,configured);
    for (auto* arg:configured) arguments.emplace_back(arg);
#if defined(__linux__)
    if (artifact.files_runtime || artifact.task_runtime || artifact.capture_runtime ||
        std::string_view(launcher)==LANG_TIMED_LAUNCHER) arguments.emplace_back("-pthread");
#endif
    if (std::string_view(LANG_PROCESS_COMPILER_TARGET).size())
        arguments.emplace_back(std::string("--target=")+LANG_PROCESS_COMPILER_TARGET);
    if (std::string_view(LANG_PROCESS_SYSROOT).size())
        arguments.emplace_back(std::string("--sysroot=")+LANG_PROCESS_SYSROOT);
#ifdef __APPLE__
    llvm::Triple triple(artifact.target);
    arguments.insert(arguments.end(),{"-arch",triple.getArch()==llvm::Triple::aarch64?"arm64":"x86_64"});
#ifdef LANG_INSTALLED_SDK
    arguments.insert(arguments.end(),{"-isysroot",apple_sdk()});
#else
    if (std::string_view(LANG_PROCESS_OSX_SYSROOT).size())
        arguments.insert(arguments.end(),{"-isysroot",LANG_PROCESS_OSX_SYSROOT});
#endif
    if (std::string_view(LANG_PROCESS_OSX_DEPLOYMENT).size())
        arguments.emplace_back(std::string("-mmacosx-version-min=")+LANG_PROCESS_OSX_DEPLOYMENT);
#endif
    auto force_symbol=[&](std::string symbol) {
#ifdef __APPLE__
        symbol.insert(0,"_");
#endif
        arguments.insert(arguments.end(),{"-Xlinker","-u","-Xlinker",symbol});
    };
    if (trace_image) force_symbol(detail::trace_exchange_symbol);
    if (timed_image) force_symbol(SYNTREL_BUNDLE_TIMED_SYMBOL);
    if (shared) {
#ifdef __APPLE__
        arguments.emplace_back("-dynamiclib");
        for (const auto* symbol:symbols) {
            arguments.insert(arguments.end(),{"-Xlinker","-exported_symbol","-Xlinker","_"+std::string(symbol)});
        }
#elif defined(__linux__)
        arguments.emplace_back("-shared");
        // Sanitizer instrumentation in a DSO can need symbols from the
        // instrumented host. RTLD_NOW checks those when loading the image.
        if (std::string_view(LANG_PROCESS_LINK_FLAGS).find("-fsanitize=")==std::string_view::npos)
            arguments.emplace_back("-Wl,-z,defs");
        auto versions=temp.path("exports.map");
        std::ofstream exports(versions);
        exports<<"{ global:";
        for (const auto* symbol:symbols) exports<<' '<<symbol<<';';
        exports<<" local: *; };\n";
        exports.close();
        if (!exports) throw Diagnostic("E_IO","cannot write temporary component export map");
        arguments.insert(arguments.end(),{"-Xlinker","--version-script","-Xlinker",versions.string()});
#else
        throw Diagnostic("E_TARGET","native components currently require macOS or Linux");
#endif
    }
#ifdef LANG_LINK_DEPENDENCIES
    auto report=temp.path("dependencies");
#ifdef LANG_SESSION_LLD
    std::optional<ReportPipe> pipe_report;
#endif
    std::vector<std::string> tools;
    std::optional<LinkSnapshot::Digest> before;
    // A receipt can validate a publication even after all bodies are evicted.
    if (session && session->budget>=sizeof(LinkSnapshot)) {
        tools=archives;
        tools.push_back(driver);
#ifdef LANG_SESSION_LLD
        tools.emplace_back(piped?lld:LANG_HOST_LD);
#else
        tools.emplace_back(LANG_HOST_LD);
#endif
        before=LinkSnapshot::tool_stamp(tools);
        session->link.report_transport="file";
#ifdef LANG_SESSION_LLD
        if (piped) {
            if (pipe_report.emplace().open()) {
                report=pipe_report->path();
                session->link.report_transport="pipe";
            } else pipe_report.reset();
        }
#endif
#ifdef __APPLE__
        arguments.insert(arguments.end(),{"-Xlinker","-dependency_info","-Xlinker",report.string()});
#else
        arguments.insert(arguments.end(),{"-Xlinker","--dependency-file="+report.string()});
#endif
    }
#else
    (void)session;
#endif
    auto first=archives.begin();
    // The launcher references the entry point, pulling it from the archive.
    if (split) {
        arguments.push_back(*first);
        // ELF linkers scan static archives in order. The generated units
        // can introduce new references to other launcher members (trace
        // hooks), so keep the launcher on the post-object pass as well.
#ifndef __linux__
        ++first;
#endif
    }
    if (split) arguments.emplace_back("-Xlinker");
    arguments.emplace_back(object.string());
    arguments.insert(arguments.end(),first,archives.end());
#ifdef LANG_BUNDLE_LAUNCHER
    if (!shared && std::string_view(launcher)==LANG_BUNDLE_LAUNCHER && std::string_view(LANG_BUNDLE_DL_LIBS).size())
        arguments.emplace_back(std::string("-l")+LANG_BUNDLE_DL_LIBS);
#endif
    arguments.insert(arguments.end(),{"-o",linked.string()});
    std::vector<llvm::StringRef> refs;
    for (const auto& arg:arguments) refs.emplace_back(arg);
    std::string failure;
    int result;
#ifdef LANG_SESSION_LLD
    if (piped) result=link_from_pipe(driver,refs,archive,failure);
    else
#endif
        result=llvm::sys::ExecuteAndWait(driver,refs,std::nullopt,{},120,0,&failure);
#if defined(LANG_SESSION_LLD) && defined(LANG_LINK_DEPENDENCIES)
    if (pipe_report) {
        pipe_report->finish();
        session->link.report_bytes=pipe_report->size();
    }
#endif
    if (session) session->link.transport=transport;
    if (result!=0)
        throw Diagnostic("E_LINK","host linker failed (status "+std::to_string(result)+")"+(failure.empty()?"":": "+failure));
#ifdef LANG_LINK_DEPENDENCIES
    if (session && session->link.report_transport=="file") session->link.report_bytes=measured_size(report);
    std::optional<LinkSnapshot> snapshot;
    if (before && before==LinkSnapshot::tool_stamp(tools)) {
        std::set<std::string> members;
#ifdef LANG_SESSION_LLD
        if (piped) members=archive_members(archives,artifact.units.size());
        if (pipe_report) snapshot=LinkSnapshot::capture_data(pipe_report->data(),object,linked,tools,members);
        else
#endif
            snapshot=LinkSnapshot::capture(report,object,linked,tools,members);
        if (snapshot) {
            const auto cost=ExecutableSession::publication_cost(*snapshot);
            if (cost>session->budget) snapshot.reset();
            else session->objects.trim_to(session->budget-cost);
        }
    }
#endif
    const auto linked_size=session?measured_size(linked):std::nullopt;
    // Atomic publication within the destination's filesystem; the old
    // destination remains until a complete, successfully linked file exists.
    std::error_code ec;
    fs::rename(linked,output,ec);
    if (ec) throw Diagnostic("E_IO","cannot publish native artifact: "+ec.message());
    if (session) session->link.published_bytes=linked_size;
#ifdef LANG_LINK_DEPENDENCIES
    if (session && snapshot)
        session->publication=std::move(snapshot);
#endif
}
// Exact session inputs, including the logical mapping of imports. Lengths
// disambiguate field boundaries even for binary data. Limits compare by value.
LinkSnapshot::Digest project_digest(const SourceProject& project,std::string_view file,const NativeOptions& options,bool profile) {
    llvm::SHA256 hash;
    auto number=[&](std::uint64_t n) {
        hash.update(llvm::StringRef(reinterpret_cast<const char*>(&n),sizeof n));
    };
    auto field=[&](std::string_view value) {
        number(value.size());
        hash.update(llvm::StringRef(value));
    };
    field(file);
    field(project.root_module());
    for (const auto* entries:{&project.sources(),&project.local_files()}) {
        number(entries->size());
        for (const auto& [key,value]:*entries) {field(key);field(value);}
    }
    // Two aliases may swap destinations without changing a single source
    // file or the set of imported modules. Include each resolved edge.
    number(project.package_imports().size());
    for (const auto& [edge,target]:project.package_imports()) {
        field(edge.first);
        field(edge.second);
        field(target);
    }
    field(options.target);
    number(static_cast<unsigned>(options.optimization));
    number(options.integer_bits);
    number(options.reserve_list_growth);
    number(options.reserve_blob_growth);
    number(profile);
    return hash.final();
}
}
BuildResult build_executable(const VerifiedModule& module,const SourceProject& project,ProcessSource source,const std::string& destination,
                      ExecutableSession* cache,NativeOptions options,bool profile) {
    auto output=output_path(source,destination);
    options.failure_details=true;
    auto emit=[&] {
        return profile?detail::emit_profiled_process(module,options,source):emit_process_object(module,options,source);
    };
    if (!options.target.empty()) {
        if (cache) throw Diagnostic("E_ARGUMENT","--target cannot be combined with --session");
        if (options.target=="macos-universal") {
            // Publish only after both slices have linked and lipo has merged them.
            TemporaryLink temp(output.parent_path());
            for (auto name:{"macos-arm64","macos-x64"}) {
                options.target=objects::resolve(name);
                link_cross(emit(),temp.path(name),options.process_limits.wall_ms!=0,profile);
            }
            const auto arm=temp.path("macos-arm64").string(),x64=temp.path("macos-x64").string();
            const auto merged=temp.path("universal").string();
            if (llvm::sys::ExecuteAndWait("/usr/bin/lipo",{"/usr/bin/lipo","-create",arm,x64,"-output",merged}))
                throw Diagnostic("E_LINK","cannot merge macOS executables with lipo");
            std::error_code ec;
            fs::rename(merged,output,ec);
            if (ec) throw Diagnostic("E_IO","cannot publish universal executable: "+ec.message());
            return {};
        }
        if (llvm::Triple(options.target).getOSName()=="plan9") {
            if (profile) throw Diagnostic("E_TARGET","Plan 9 builds use a separate runtime without data cost reporting");
            link_plan9(module,options,output);
            return {};
        }
        if (options.process_limits.output_timeout_ms && llvm::Triple(options.target).isOSWindows())
            throw Diagnostic("E_TARGET","Windows cross-build does not support output timeouts");
        link_cross(emit(),output,options.process_limits.wall_ms!=0,profile);
        return {};
    }
    const auto* launcher=options.process_limits.wall_ms?LANG_TIMED_LAUNCHER:LANG_PROCESS_LAUNCHER;
    if (cache) {
        const auto key=cache->budget?project_digest(project,source.file,options,profile):LinkSnapshot::Digest{};
        if (cache->publication && cache->project_key==key && cache->process_limits==options.process_limits &&
            cache->publication->matches(output))
            return {true,false,cache->published_functions,0};

        // Once compilation replaces the object cache, an old receipt cannot
        // survive a failure and be paired with the new objects.
        auto previous=std::exchange(cache->publication,std::nullopt);
        auto built=cache->objects.compile(module,options,source,profile);
        const auto generated=built.artifact->units.size()-built.reused_functions;
        cache->project_key=key;
        cache->process_limits=options.process_limits;
        cache->published_functions=built.artifact->units.size();
        if (built.reused && previous && previous->matches(output)) {
            cache->publication=std::move(previous);
            return {true,false,built.reused_functions,generated};
        }
        link_artifact(*built.artifact,output,{},launcher,cache);
        return {built.reused,true,built.reused_functions,generated};
    }
    link_artifact(emit(),output,{},launcher);
    return {};
}
NativeProperty build_native_property(const VerifiedModule& module,const Function& function,
                                     ProcessSource source,ExecutionLimits limits) {
    // Keep the loaded component alive across candidates. Unload the image
    // before removing the private link directory, also on failure.
    struct Property {
        TemporaryLink scratch;
        std::optional<NativeComponent> code;
        explicit Property(const fs::path& parent):scratch(parent) {}
    };
    std::error_code ec;
    auto parent=fs::temp_directory_path(ec);
    if (ec) throw Diagnostic("E_IO","cannot locate temporary test directory: "+ec.message());
    auto property=std::make_shared<Property>(parent);
    const auto path=property->scratch.path("property").string();
    build_component(module,function.name,source,path,limits.trace_calls);
    property->code.emplace(function,path,ComponentRetention::Pinned);
    return [property,limits](const std::vector<Value>& args) {
        property->code->execute(args,limits);
    };
}

std::optional<LinkSnapshot::Digest> native_test_inputs(const SourceProject& project,std::string_view file) {
#if defined(LANG_LINK_DEPENDENCIES) && (defined(__APPLE__) || defined(__linux__))
    // The configured linker can be a shim. Track the selected tool as
    // well, once per invocation. Custom linker selectors require a cold run.
    static const auto tools=[]() -> std::optional<LinkSnapshot::Digest> {
        std::string_view flags=LANG_PROCESS_LINK_FLAGS;
        for (auto selector:{"-fuse-ld","--ld-path","-B","--config","-specs","@"})
            if (flags.find(selector)!=flags.npos) return {};
        std::vector<std::string> paths;
        auto resolve=[&](const char* command,std::vector<std::string_view> args) {
            auto result=child_process::capture(command,args.data(),args.size(),
                [](const void* input,std::size_t i){return static_cast<const std::string_view*>(input)[i];},
                15000,16384,32768);
            if (result.status!=SYNTREL_CHILD_OK || result.signaled || result.detail) return false;
            auto& path=result.standard_output;
            while (!path.empty() && (path.back()=='\n' || path.back()=='\r')) path.pop_back();
            if (path.empty() || path.find_first_of("\n\r")!=path.npos || path.find('\0')!=path.npos) return false;
            if (!fs::path(path).is_absolute()) {
                auto selected=llvm::sys::findProgramByName(path);
                if (!selected) return false;
                path=*selected;
            }
            paths.push_back(path);
            return true;
        };
        if (!resolve(LANG_PROCESS_LINKER,{"-print-prog-name=ld"})) return {};
#ifdef __APPLE__
        if (!resolve("/usr/bin/xcrun",{"--find","ld"}) ||
            !resolve("/usr/bin/xcrun",{"--find","clang++"})) return {};
#endif
        return LinkSnapshot::tool_stamp(paths);
    }();
    if (!tools) return {};
    // The test harness links all roots together. Bind its entire source graph,
    // including package aliases, plus the environment inherited by the driver.
    llvm::SHA256 hash;
    hash.update(*tools);
    hash.update(project_digest(project,file,NativeOptions{},false));
    auto field=[&](llvm::StringRef value) {
        hash.update(value);
        hash.update(llvm::StringRef("\0",1));
    };
    struct utsname host{};
    if (uname(&host)) return {};
    field(host.sysname); field(host.release); field(host.version); field(host.machine);
#ifdef LANG_INSTALLED_SDK
    field(sdk_root().string());
#ifdef __APPLE__
    field(apple_sdk());
#endif
#endif
#ifdef __APPLE__
    auto env=*_NSGetEnviron();
#else
    auto env=environ;
#endif
    for (;env && *env;++env) field(*env);
    return hash.final();
#else
    (void)project; (void)file;
    return {};
#endif
}

NativeTestSuite build_native_tests(const VerifiedModule& module,std::span<const std::string_view> names,
                                          ProcessSource source,ExecutionLimits limits,ExecutableSession* receipt) {
    std::error_code ec;
    auto parent=fs::temp_directory_path(ec);
    if (ec) throw Diagnostic("E_IO","cannot locate temporary test directory: "+ec.message());
    auto scratch=std::make_shared<TemporaryLink>(parent);
    const auto binary=scratch->path("suite");
    NativeOptions options;
    options.process_limits=limits;
    link_artifact(emit_test_object(module,names,options,source),binary,{},LANG_PROCESS_LAUNCHER,receipt);
    // Keep the linked suite alive for the loop, retaining only one diagnostic.
    return [scratch,timeout=limits.wall_ms?std::optional{limits.wall_ms}:std::nullopt](std::size_t i)->std::string {
        auto index=std::to_string(i);
        auto result=child_process::capture(scratch->path("suite").string(),&index,1,
            [](const void* input,std::size_t)->std::string_view {return *static_cast<const std::string*>(input);},
            timeout,65536,131072);
        if (result.status==SYNTREL_CHILD_TIMED_OUT) return "error[E_LIMIT]: native test timed out\n";
        if (result.status!=SYNTREL_CHILD_OK)
            return "error[E_TEST]: native test process failed, status "+std::to_string(result.status)+"\n";
        if (result.signaled)
            return "error[E_TEST]: native test terminated by signal "+std::to_string(result.detail)+"\n";
        if (!result.standard_error.empty()) return std::move(result.standard_error);
        if (result.detail || !result.standard_output.empty())
            return "error[E_TEST]: unexpected native test output or exit status "+std::to_string(result.detail)+"\n";
        return {};
    };
}
void check_client_link(const VerifiedModule& module,const SourceProject& project,ProcessSource source) {
    std::error_code ec;
    auto parent=fs::temp_directory_path(ec);
    if (ec) throw Diagnostic("E_IO","cannot locate temporary directory for client link: "+ec.message());
    TemporaryLink scratch(parent);
    build_executable(module,project,source,scratch.path("client").string());
}
void build_mobile(bool android,const VerifiedModule& module,std::string_view entry,const std::string& destination) {
#ifdef LANG_INSTALLED_SDK
    const auto kit=sdk_root()/"share/syntrel/compiler";
#else
    const fs::path kit=LANG_PORTABLE_ROOT;
#endif
    const auto output=fs::absolute(destination);
    TemporaryLink temp(output.parent_path());
    detail::package_mobile(android,module,entry,kit,temp.path("mobile"),output);
}
void build_component(const VerifiedModule& module,std::string_view name,ProcessSource source,
                     const std::string& destination,bool trace) {
    auto output=output_path(source,destination);
    auto object=emit_component_object(module,name,source,trace);
    const auto& entry=object.entry;
    link_artifact({std::move(object.target),entry.bigint_runtime,entry.blob_runtime,entry.list_runtime,
                  entry.io_runtime,std::move(object.object),entry.float_runtime,false,false,entry.task_runtime},output,{detail::component_symbol,detail::native_entry_symbol(entry)},
                  LANG_PROCESS_LAUNCHER,nullptr,trace);
}

void build_bundle(const std::string& destination,std::span<const std::string_view> specifications,SourceProject& project,
                  const PackageGraph* packages,bool specialize,ExecutionLimits limits) {
#ifdef LANG_BUNDLE_LAUNCHER
    const auto specialization=specialize?host_bundle_specialization():SYNTREL_BUNDLE_GENERIC;
    if (specialize && specialization==SYNTREL_BUNDLE_GENERIC)
        throw Diagnostic("E_TARGET","this platform has no specialized bundle CPU profile");
    if (specifications.empty() || specifications.size()>SYNTREL_BUNDLE_MAX_PROFILES)
        throw Diagnostic("E_ARGUMENT","a bundle needs one to "+std::to_string(SYNTREL_BUNDLE_MAX_PROFILES)+" profiles");
    // Parse the list before building or creating temporary files.
    std::set<std::string_view> names;
    std::vector<std::pair<std::string_view,std::string_view>> sources;
    for (auto specification:specifications) {
        auto divider=specification.find('=');
        if (divider==specification.npos || divider+1==specification.size())
            throw Diagnostic("E_ARGUMENT","use profile=source.lsyn for each bundle profile");
        auto name=specification.substr(0,divider);
        constexpr std::string_view alphanumeric="abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
        if (name.empty() || name.size()>SYNTREL_BUNDLE_MAX_NAME
            || alphanumeric.find(name.front())==alphanumeric.npos
            || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")!=name.npos)
            throw Diagnostic("E_ARGUMENT","profile name must start with an ASCII letter or digit and use at most 64 letters, digits, underscores or hyphens");
        if (!names.insert(name).second)
            throw Diagnostic("E_ARGUMENT","duplicate bundle profile '"+std::string(name)+"'");
        sources.emplace_back(name,specification.substr(divider+1));
    }

    std::error_code error;
    auto output=fs::absolute(destination,error);
    if (destination.empty() || error) throw Diagnostic("E_IO","invalid bundle output path");
    if (!output.has_filename()) output=output.parent_path();
    if (fs::exists(fs::symlink_status(output,error)) || (error && error!=std::errc::no_such_file_or_directory))
        throw Diagnostic("E_IO","bundle output must be a new directory");
    const auto parent=output.parent_path();
    if (!fs::is_directory(parent,error)) throw Diagnostic("E_IO","bundle output directory's parent does not exist");

    TemporaryLink staging(parent);
    const auto bundle=staging.path("bundle");
    const auto components=bundle/"components";
    if (!fs::create_directories(components,error)) throw Diagnostic("E_IO","cannot create bundle staging directory: "+error.message());
#ifdef __APPLE__
    constexpr auto suffix=".dylib";
#else
    constexpr auto suffix=".so";
#endif
    NativeOptions options;
    options.process_limits=limits;
    std::vector<ProcessProfile> profiles;
    std::size_t contract_bytes=0;
    for (auto [name,source]:sources) {
        const std::string path(source);
        const auto frontend_limits=frontend::local_input;
        const auto verified=hir::compile(project.load(path,frontend_limits,packages),{frontend_limits.numeric,frontend_limits.nesting});
        auto contract=detail::component_contract(verified.entrypoint(),true);
        // A replacement with the same signature must also honor the launch policy.
        if (limits!=ExecutionLimits{}) {
            contract+="\nlimits-v1";
            for (auto value:std::initializer_list<uint64_t>{limits.steps,limits.call_depth,limits.bigint_bits,
                 limits.bigint_live_bytes,limits.blob_bytes,limits.blob_live_bytes,limits.list_elements,
                 limits.list_live_bytes,limits.list_work_bytes,limits.io_bytes,limits.file_io_bytes,
                 limits.process_attempts,limits.output_timeout_ms,limits.wall_ms,limits.trace_calls})
                contract+=" "+std::to_string(value);
        }
        if (contract.size()>SYNTREL_BUNDLE_MAX_CONTRACT-contract_bytes)
            throw Diagnostic("E_LIMIT","bundle profile table exceeds contract metadata budget",verified.entrypoint().span);
        contract_bytes+=contract.size();
        profiles.push_back({std::string(name),std::move(contract)});
        std::vector<ProcessSourceFile> dependencies;
        for (const auto& [file,text]:project.sources()) if (file!=path) dependencies.push_back({file,text});
        const ProcessSource location{path,project.source(path),dependencies};
        const auto slot=std::to_string(profiles.size()-1);
        auto link_variant=[&](syntrel_bundle_cpu cpu) {
            auto image=emit_process_component(verified,profiles.back(),location,cpu,options);
            link_artifact(image,components/(slot+bundle_cpu_suffix(cpu)+suffix),
                          {SYNTREL_BUNDLE_INFO_SYMBOL,SYNTREL_BUNDLE_ENTRY_SYMBOL},
                          limits.wall_ms?LANG_TIMED_LAUNCHER:LANG_PROCESS_LAUNCHER,nullptr,limits.trace_calls);
        };
        link_variant(SYNTREL_BUNDLE_GENERIC);
        if (specialize) link_variant(specialization);
    }
    link_artifact(emit_bundle_index(profiles,specialization,options),bundle/"run",{},LANG_BUNDLE_LAUNCHER);
#ifdef __APPLE__
    const auto published=renamex_np(bundle.c_str(),output.c_str(),RENAME_EXCL);
#else
    const auto published=renameat2(AT_FDCWD,bundle.c_str(),AT_FDCWD,output.c_str(),RENAME_NOREPLACE);
#endif
    if (published!=0) throw Diagnostic("E_IO","cannot publish bundle: "+std::error_code(errno,std::generic_category()).message());
#else
    (void)destination;
    (void)specifications;
    (void)packages;
    (void)project;
    (void)specialize;
    (void)limits;
    throw Diagnostic("E_TARGET","native bundles currently require macOS or Linux");
#endif
}

}
