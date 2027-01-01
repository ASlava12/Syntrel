#include "check_cache.hpp"
#include "session_key.hpp"
#include "direct_calls.hpp"
#include <llvm/ADT/StringExtras.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/SHA256.h>
#include <llvm/TargetParser/Host.h>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#if defined(__unix__) || defined(__APPLE__)
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lang {
namespace {
namespace fs=std::filesystem;
constexpr std::size_t width=32,maximum=65536,link_limit=4*1024*1024;
void append_size(std::string& body,std::size_t n) {
    for (unsigned i=0;i<4;++i) body.push_back(static_cast<char>((n>>(8*i))&255));
}
std::size_t read_size(std::string_view& body) {
    std::size_t n=0;
    for (unsigned i=0;i<4;++i) n|=std::size_t(static_cast<unsigned char>(body[i]))<<(8*i);
    body.remove_prefix(4);
    return n;
}
struct Hash {
    llvm::SHA256 state;
    void number(std::uint64_t value) {
        state.update(llvm::StringRef(reinterpret_cast<const char*>(&value),sizeof(value)));
    }
    void add(std::string_view text) {
        number(text.size());
        state.update(llvm::StringRef(text.data(),text.size()));
    }
    std::string finish() {
        auto bytes=state.final();
        return {reinterpret_cast<const char*>(bytes.data()),bytes.size()};
    }
};
std::string digest(std::string_view text) {
    Hash h;
    h.add(text);
    return h.finish();
}
#if defined(__unix__) || defined(__APPLE__)
bool private_file(int fd,bool directory) {
    struct stat s{};
    return fd>=0 && !fstat(fd,&s) && s.st_uid==geteuid() && !(s.st_mode&0077) &&
        (directory?S_ISDIR(s.st_mode):S_ISREG(s.st_mode) && s.st_nlink==1);
}
bool compiler_identity(Hash& hash) {
    static int anchor;
    std::ifstream input(llvm::sys::fs::getMainExecutable("syntrel",&anchor),std::ios::binary);
    if (!input) return false;
    llvm::SHA256 binary;
    std::array<char,32768> buf;
    while (input) {
        input.read(buf.data(),buf.size());
        binary.update(llvm::StringRef(buf.data(),input.gcount()));
    }
    if (!input.eof() || input.bad()) return false;
    hash.state.update(binary.final());
    hash.add(LLVM_VERSION_STRING);
    hash.add(llvm::sys::getProcessTriple());
    hash.add(llvm::sys::getHostCPUName().str());
    // LLVM can be updated independently of the driver.
    Dl_info lib{};
    struct stat info{};
    if (!dladdr(reinterpret_cast<const void*>(&llvm::sys::getHostCPUName),&lib) ||
        !lib.dli_fname || stat(lib.dli_fname,&info)) return false;
    hash.add(lib.dli_fname);
    hash.number(info.st_dev);
    hash.number(info.st_ino);
    hash.number(info.st_size);
    hash.number(info.st_ctime);
#ifdef __APPLE__
    hash.number(info.st_ctimespec.tv_nsec);
#else
    hash.number(info.st_ctim.tv_nsec);
#endif
    return true;
}
int user_cache() {
    const char* xdg=std::getenv("XDG_CACHE_HOME");
    const char* home=std::getenv("HOME");
    fs::path base;
    if (xdg && fs::path(xdg).is_absolute()) base=xdg;
    else if (home && fs::path(home).is_absolute()) base=fs::path(home)/".cache";
    else return -1;
    if (mkdir(base.c_str(),0700) && errno!=EEXIST) return -1;
    const auto path=base/"syntrel-checks-v1";
    if (mkdir(path.c_str(),0700) && errno!=EEXIST) return -1;
    int fd=open(path.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (private_file(fd,true)) return fd;
    if (fd>=0) close(fd);
    return -1;
}
#endif
}

CheckCache::CheckCache(const ExecutionLimits& limits,unsigned mode,bool native):native_(native) {
#if defined(__unix__) || defined(__APPLE__)
    std::error_code ec;
    auto cwd=fs::current_path(ec);
    Hash hash;
    if (!ec && compiler_identity(hash)) {
        const auto& [steps,depth,bits,big_live,blob,blob_live,list,list_live,work,io,file,attempts,timeout,wall,trace]=limits;
        hash.add("Syntrel verified checks v1");
        hash.add(cwd.string());
        hash.number(mode);
        for (auto v:std::array<std::uint64_t,15>{steps,depth,bits,big_live,blob,blob_live,list,list_live,
                                                work,io,file,attempts,timeout,wall,trace}) hash.number(v);
        context_=hash.finish();
        file_=llvm::toHex(llvm::StringRef(digest(cwd.string())))+(native_?".aot":".checks");
        directory_=user_cache();
    }
    if (directory_>=0) {
        int fd=openat(directory_,file_.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
        if (fd<0) return;
        const auto limit=(maximum+1)*width+(native_?link_limit+4:0);
        std::string data;
        if (private_file(fd,false)) {
            std::array<char,8192> block;
            while (data.size()<=limit) {
                auto n=read(fd,block.data(),block.size());
                if (n<0) data.clear();
                if (n<=0) break;
                data.append(block.data(),n);
            }
        }
        close(fd);
        if (data.size()<width || data.size()>limit ||
            data.substr(0,width)!=digest(std::string_view(data).substr(width))) return;
        load(std::string_view(data).substr(width));
        return;
    }
#else
    (void)limits;
    (void)mode;
#endif
    std::cerr<<"Check cache unavailable. Running all checks.\n";
}
void CheckCache::load(std::string_view body) {
    std::map<std::string,LinkSnapshot> parsed;
    if (native_) {
        if (body.size()<4) return;
        auto size=read_size(body);
        if (size>link_limit || size>body.size()) return;
        auto records=body.substr(0,size);
        body.remove_prefix(size);
        while (!records.empty()) {
            if (records.size()<4+2*width) return;
            auto n=read_size(records);
            if (!n || n>LinkSnapshot::limit || n>records.size()-2*width) return;
            auto [it,unique]=parsed.try_emplace(std::string(records.substr(0,width)));
            if (!unique) return;
            std::memcpy(it->second.inputs.data(),records.data()+width,width);
            it->second.paths.assign(records.substr(2*width,n));
            records.remove_prefix(2*width+n);
        }
    }
    if (body.size()%width || body.size()>maximum*width) return;
    links_=std::move(parsed);
    for (std::size_t i=0;i<body.size();i+=width) previous_.emplace(body.substr(i,width));
}

std::string CheckCache::suite_key(const LinkSnapshot::Digest& inputs) const {
    if (directory_<0 || !native_) return {};
    Hash h;
    h.add(context_);
    h.state.update(inputs);
    return h.finish();
}
bool CheckCache::reuse_suite(const std::string& id) {
    auto entry=links_.find(id);
    if (entry==links_.end() || !entry->second.inputs_match()) return false;
    passed_suite(id,entry->second);
    return true;
}
void CheckCache::passed_suite(const std::string& id,const LinkSnapshot& inputs) {
    if (id.size()!=width || inputs.paths.empty() ||
        saved_links_.size()+4+2*width+inputs.paths.size()>link_limit) return;
    append_size(saved_links_,inputs.paths.size());
    saved_links_+=id;
    saved_links_.append(reinterpret_cast<const char*>(inputs.inputs.data()),width);
    saved_links_+=inputs.paths;
}

CheckCache::~CheckCache() {
#if defined(__unix__) || defined(__APPLE__)
    if (directory_>=0) close(directory_);
#endif
}

std::string CheckCache::key(const VerifiedModule& module,const std::vector<std::string>& roots,bool proof) const {
    if (directory_<0) return {};
    if (!proof && (roots.size()!=1 || !module.function(roots.front()).parameters.empty())) return {};
    Hash h;
    h.add(context_);
    h.number(proof);
    h.number(roots.size());
    std::set<std::string> pending,seen;
    for (const auto& name:roots) {
        h.add(name); // preserve duplicate arguments and order of header call descriptions
        pending.insert(name);
    }
    while (!pending.empty()) {
        auto name=pending.extract(pending.begin());
        if (!seen.insert(name.value()).second) continue;
        const auto& fn=module.function(name.value());
        if (fn.inferred_effects & (effect_io|effect_suspend)) return {};
        // Null order list keeps the exact byte order, even for proofs.
        auto key=detail::QueryKeyWriter::pack(8*1024*1024,fn,nullptr);
        if (key.bytes.empty() || !key.backed.empty()) return {};
        h.add(key.bytes);
        for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
            if (proof && inst.op==Op::CallIndirect) return {};
            visit_call_edges(inst,CallEdges::TestDependencies,[&](const auto& target){pending.insert(target);});
        }
    }
    return h.finish();
}
void CheckCache::passed(const std::string& id) {
    if (!id.empty() && next_.size()<maximum) next_.insert(id);
}
void CheckCache::save() const {
#if defined(__unix__) || defined(__APPLE__)
    if (directory_<0 || (!native_ && next_==previous_)) return;
    std::string body;
    if (native_) {
        append_size(body,saved_links_.size());
        body+=saved_links_;
    }
    for (const auto& key:next_) body+=key;
    auto data=digest(body)+body;
    auto temp=file_+"."+std::to_string(getpid())+".tmp";
    int fd=openat(directory_,temp.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    if (fd>=0) {
        std::size_t pos=0;
        while (pos<data.size()) {
            auto n=write(fd,data.data()+pos,data.size()-pos);
            if (n<=0) break;
            pos+=n;
        }
        if (!close(fd) && pos==data.size() && !renameat(directory_,temp.c_str(),directory_,file_.c_str())) return;
        unlinkat(directory_,temp.c_str(),0);
    }
    std::cerr<<"Could not save check cache.\n";
#endif
}
}
