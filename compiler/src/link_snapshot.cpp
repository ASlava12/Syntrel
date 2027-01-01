#include "link_snapshot.hpp"
#include <llvm/Support/SHA256.h>
#include <llvm/ADT/StringRef.h>
#include <cerrno>
#include <fstream>
#include <set>
#include <string_view>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lang {
namespace {
namespace fs=std::filesystem;
using Digest=LinkSnapshot::Digest;
using Paths=std::set<std::string>;
bool collect(std::string_view data,const fs::path& object,const fs::path& executable,Paths& paths) {
    bool found=false;
    auto object_path=object.string();
    auto input=[&](std::string_view path,bool missing=false) {
        if (path.empty() || path.find('\0')!=path.npos) return false;
        if (!missing && path==object_path) found=true;
        else paths.insert(std::string(missing?"-":"+")+std::string(path));
        return true;
    };
    if (!data.empty() && data.front()=='\0') {
        // ld64 dependency_info records: opcode, bytes, NUL.
        while (!data.empty()) {
            auto op=static_cast<unsigned char>(data.front());
            data.remove_prefix(1);
            auto end=data.find('\0');
            if (end==data.npos) return false;
            auto name=data.substr(0,end);
            data.remove_prefix(end+1);
            switch (op) {
            case 0: break; // version
            // A prefix ending at a record boundary can look well formed.
            // Only a final output record confirms the complete input list.
            case 0x40: return found && data.empty() && name==executable.string();
            case 0x10: case 0x11: if (!input(name,op==0x11)) return false;break;
            default: return false;
            }
        }
        return false;
    }
    if (data.find('\0')!=data.npos) return false;
    // GNU ld / lld emit a Make rule followed by optional phony rules.
    // Accept only literal prerequisites. Unsupported syntax forces a link.
    auto colon=data.find(':');
    if (colon==data.npos) return false;
    data.remove_prefix(colon+1);
    // BFD writes a single unescaped prerequisite per continuation line,
    // including spaces in directory names. lld can use escaped Make words.
    constexpr std::string_view continuation=" \\\n  ";
    if (data.starts_with(continuation) && data.find("\\ ")==data.npos) {
        while (data.starts_with(continuation)) {
            data.remove_prefix(continuation.size());
            auto end=data.find('\n');
            if (end==data.npos) return false;
            auto line=data.substr(0,end);
            if (!line.ends_with(" \\")) return input(line) && found;
            if (!input(line.substr(0,line.size()-2))) return false;
            data.remove_prefix(end-2);
        }
        return false;
    }
    std::string token;
    for (std::size_t i=0;i<data.size();++i) {
        char c=data[i];
        if (c=='\\') {
            if (++i==data.size()) return false;
            c=data[i];
            if (c=='\n') c=' ';
            else if (c==' ' || c=='\\' || c=='#') {token+=c;continue;}
            else return false;
        }
        if (c=='$' || c=='#' || c==':' || c=='\0') return false;
        if (c==' ' || c=='\t' || c=='\r' || c=='\n') {
            if (!token.empty() && !input(token)) return false;
            token.clear();
            if (c=='\n') return found;
        } else token+=c;
    }
    return false;
}

#if defined(__unix__) || defined(__APPLE__)
void identity(llvm::SHA256& hash,const struct stat& s,bool times=true) {
    auto add=[&](auto v){hash.update(llvm::StringRef(reinterpret_cast<const char*>(&v),sizeof v));};
    add(s.st_dev);add(s.st_ino);add(s.st_mode);add(s.st_size);
    if (!times) return;
#ifdef __APPLE__
    add(s.st_mtimespec.tv_sec);add(s.st_mtimespec.tv_nsec);
    add(s.st_ctimespec.tv_sec);add(s.st_ctimespec.tv_nsec);
#else
    add(s.st_mtim.tv_sec);add(s.st_mtim.tv_nsec);
    add(s.st_ctim.tv_sec);add(s.st_ctim.tv_nsec);
#endif
}
#endif
// Adjacent sorted dependencies often share a long SDK directory prefix.
// Encode a two-byte prefix length followed by the remaining path and NUL.
// The leading +/- is part of the path, so a change of kind resets the prefix.
void append_path(std::string& encoded,std::string_view previous,std::string_view path) {
    std::size_t common=0;
    while (common<previous.size() && common<path.size() && common<65535 &&
           previous[common]==path[common]) ++common;
    encoded.push_back(static_cast<char>(common&255));
    encoded.push_back(static_cast<char>(common>>8));
    encoded.append(path.substr(common)).push_back('\0');
}
std::optional<Digest> inputs_digest(const std::string& paths) {
#if defined(__unix__) || defined(__APPLE__)
    llvm::SHA256 hash;
    std::string path;
    std::size_t expanded=0;
    for (std::size_t i=0;i<paths.size();) {
        if (paths.size()-i<3) return {};
        auto common=static_cast<unsigned char>(paths[i])+
                    256u*static_cast<unsigned char>(paths[i+1]);
        i+=2;
        auto end=paths.find('\0',i);
        if (end==std::string::npos || common>path.size()) return {};
        path.resize(common);
        path.append(paths,i,end-i);
        if (path.size()<2 || path.size()>=LinkSnapshot::limit-expanded) return {};
        expanded+=path.size()+1;
        struct stat s{};
        if (::stat(path.c_str()+1,&s)) {
            if (path[0]!='-' || (errno!=ENOENT && errno!=ENOTDIR)) return {};
        } else {
            if (path[0]!='+' || !S_ISREG(s.st_mode)) return {};
            identity(hash,s);
        }
        i=end+1;
    }
    return hash.final();
#else
    return {};
#endif
}
std::optional<Digest> output_digest(const fs::path& executable) {
#if defined(__unix__) || defined(__APPLE__)
    struct stat s{};
    if (::lstat(executable.c_str(),&s) || !S_ISREG(s.st_mode) || ::access(executable.c_str(),X_OK)) return {};
    llvm::SHA256 hash;
    // Hash the linker output before atomic publication. Rename can update
    // ctime, so compare the inode, mode, size and actual bytes instead.
    identity(hash,s,false);
    std::ifstream in(executable,std::ios::binary);
    char buffer[32768];
    while (in.read(buffer,sizeof buffer) || in.gcount())
        hash.update(llvm::StringRef(buffer,static_cast<std::size_t>(in.gcount())));
    if (!in.eof() || in.bad()) return {};
    return hash.final();
#else
    return {};
#endif
}
}

std::optional<LinkSnapshot::Digest> LinkSnapshot::tool_stamp(const std::vector<std::string>& tools) {
    std::string paths;
    for (const auto& tool:tools) append_path(paths,{},"+"+tool);
    return inputs_digest(paths);
}
std::optional<LinkSnapshot> LinkSnapshot::capture(const fs::path& report,const fs::path& object,
                                                  const fs::path& executable,const std::vector<std::string>& tools,
                                                  const std::set<std::string>& members) {
    std::ifstream in(report,std::ios::binary|std::ios::ate);
    auto size=in.tellg();
    if (size<=0 || size>static_cast<std::streamoff>(limit)) return {};
    std::string data(static_cast<std::size_t>(size),'\0');
    if (!in.seekg(0).read(data.data(),size)) return {};
    return capture_data(data,object,executable,tools,members);
}
std::optional<LinkSnapshot> LinkSnapshot::capture_data(std::string_view data,const fs::path& object,
                                                  const fs::path& executable,const std::vector<std::string>& tools,
                                                  const std::set<std::string>& members) {
    if (data.empty() || data.size()>limit) return {};
    Paths dependencies;
    if (!collect(data,object,executable,dependencies)) return {};
    // Mach-O LLD reports both archives and bare member names. Accept
    // only confirmed members of tracked archives. A real standalone
    // input of the same name must still be tracked.
    for (const auto& name:members) {
        auto dep=dependencies.find("+"+name);
        if (dep==dependencies.end() || name.find('/')!=name.npos) continue;
        std::error_code ec;
        if (!fs::exists(name,ec) && !ec) {
            dependencies.erase(dep);
            dependencies.insert("-"+name);
        }
    }
    for (const auto& tool:tools) dependencies.insert("+"+tool);
    LinkSnapshot receipt;
    std::string_view previous;
    std::size_t expanded=0;
    for (const auto& path:dependencies) {
        if (path.size()>=limit-expanded) return {};
        expanded+=path.size()+1;
        append_path(receipt.paths,previous,path);
        previous=path;
    }
    receipt.paths.shrink_to_fit();
    auto inputs=inputs_digest(receipt.paths);
    auto output=output_digest(executable);
    if (!inputs || !output || receipt.charge()>limit) return {};
    receipt.inputs=*inputs;
    receipt.output=*output;
    return receipt;
}
bool LinkSnapshot::inputs_match() const {
    return !paths.empty() && inputs_digest(paths)==inputs;
}
bool LinkSnapshot::matches(const fs::path& executable) const {
    return inputs_match() && output_digest(executable)==output;
}
}
