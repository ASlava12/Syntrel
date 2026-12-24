#include "package.hpp"
#include "sdk_metadata.hpp"
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>
#include <algorithm>
#include <fstream>
#include <sstream>

namespace lang {
// Do not allocate the reported size up front. Detect short reads and
// changes in length while loading a manifest, registry or lock.
std::string read_package_text(const std::string& path,std::string_view kind) {
    std::error_code ec;
    auto size=std::filesystem::file_size(path,ec);
    auto failure=[&] { return Diagnostic("E_IO","cannot read "+std::string(kind)+" '"+path+"'"); };
    std::ifstream input(path,std::ios::binary);
    if (ec || !input) throw failure();
    std::string text;
    if (size>text.max_size()) throw Diagnostic("E_LIMIT","package file cannot fit in a string");
    char buffer[8192];
    while (text.size()<size) {
        auto count=std::min<std::uintmax_t>(size-text.size(),sizeof buffer);
        if (!input.read(buffer,count)) throw failure();
        text.append(buffer,count);
    }
    if (input.peek()!=std::char_traits<char>::eof() || input.bad()) throw failure();
    return text;
}

namespace {

std::optional<std::string> existing(const std::string& path) {
    namespace fs=std::filesystem;
    std::error_code ec;
    const auto status=fs::symlink_status(path,ec);
    if (status.type()==fs::file_type::not_found) return {};
    if (ec || !fs::is_regular_file(status))
        throw Diagnostic("E_LOCK","expected a regular lock file at '"+path+"'");
    auto bytes=read_package_text(path,"lock file");
    if (!bytes.starts_with(sdk::lock_header)) throw Diagnostic("E_LOCK","unrecognized lock file '"+path+"'");
    return bytes;
}

}

void write_package_file(const std::string& path,const std::function<void(llvm::raw_fd_ostream&)>& write) {
    auto tmp=llvm::sys::fs::TempFile::create(path+".tmp-%%%%%%");
    if (!tmp) throw Diagnostic("E_IO","cannot create package file: "+llvm::toString(tmp.takeError()));
    try {
        llvm::raw_fd_ostream stream(tmp->FD,false);
        try {
            write(stream);
            stream.flush();
            if (stream.has_error()) throw Diagnostic("E_IO","cannot write package file '"+path+"'");
        } catch (...) {
            stream.flush();
            stream.clear_error();
            throw;
        }
    } catch (...) {
        llvm::consumeError(tmp->discard());
        throw;
    }
    if (auto error=tmp->keep(path))
        throw Diagnostic("E_IO","cannot publish package file: "+llvm::toString(std::move(error)));
}

void publish_package_file(const std::string& path,const std::string& data) {
    write_package_file(path,[&](auto& stream) { stream<<data; });
}

std::string PackageGraph::digest(std::string_view contents) {
    llvm::SHA256 hash;
    hash.update(llvm::StringRef(contents));
    return llvm::toHex(hash.final());
}

std::string PackageGraph::lock_header() const {
    std::string text(sdk::lock_header);
    text+="root "+root_+"\n";
    if (!index_.empty()) text+="registry "+index_+"\n";
    for (const auto& [id,package]:packages_) {
        text+="manifest "+id+" "+package.digest+"\n";
        for (const auto& [binding,dep]:package.dependencies) {
            text+="dependency "+id+" "+binding+" "+dep.resolved+"\n";
            if (!dep.release.empty())
                text+="release "+id+" "+binding+" "+dep.release+"\n";
            if (dep.manifest.starts_with("git+"))
                text+="git "+id+" "+binding+" "+dep.manifest.substr(dep.manifest.find('#')+1)+"\n";
        }
    }
    return text;
}

std::optional<PackageGraph::Pins> PackageGraph::read_lock(bool required) {
    auto bytes=existing(lock_path_);
    if (!bytes) {
        if (required) throw Diagnostic("E_LOCK","missing package lock '"+lock_path_+"'");
        return {};
    }
    Pins pins;
    bool sources=false;
    locked_sources_.emplace();
    std::istringstream input(std::move(*bytes));
    for (std::string line;std::getline(input,line);) {
        std::istringstream fields(line);
        std::string tag,name,hash,extra;
        if (!sources && !line.starts_with("source ")) {
            pins.header+=line+"\n";
            if (line.starts_with("dependency ")) {
                std::string parent,binding,target;
                if (!(fields>>tag>>parent>>binding>>target) || (fields>>extra) ||
                    !pins.edges.emplace(std::pair{parent,binding},target).second)
                    throw Diagnostic("E_LOCK","invalid dependency record in '"+lock_path_+"'");
            }
            continue;
        }
        sources=true;
        if (!(fields>>tag>>name>>hash) || tag!="source" || (fields>>extra) || hash.size()!=64 ||
            hash.find_first_not_of("0123456789ABCDEF")!=hash.npos ||
            !locked_sources_->emplace(name,hash).second)
            throw Diagnostic("E_LOCK","invalid source record in '"+lock_path_+"'");
    }
    return pins;
}

void PackageGraph::verify_source(const std::string& module,std::string_view contents) const {
    if (!locked_sources_) return;
    auto found=locked_sources_->find(module);
    if (found==locked_sources_->end() || found->second!=digest(contents))
        throw Diagnostic("E_LOCK","dependency source '"+module+"' differs from '"+lock_path_+"'");
}

bool PackageGraph::lock(bool check) const {
    auto old=existing(lock_path_);
    if (check && !old) throw Diagnostic("E_LOCK","missing package lock '"+lock_path_+"'");
    auto next=lock_header()+source_snapshot();
    if (old && *old==next) return false;
    if (check) throw Diagnostic("E_LOCK","package lock is out of date: '"+lock_path_+"'");
    publish_package_file(lock_path_,next);
    return true;
}
}
