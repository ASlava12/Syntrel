#pragma once
#include <array>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace llvm { class raw_fd_ostream; }

namespace lang {
struct GitFetchOptions {
    std::string ca_file;
    std::map<std::string,std::string> helpers;
};

class GitSources {
    GitFetchOptions options_;
    struct Blob {
        bool downloaded{};
        std::uint64_t offset{},size{};
        std::array<std::uint8_t,32> digest{};
    };
    using Files=std::map<std::string,Blob>;
    std::shared_ptr<std::FILE> store_,scratch_;
    std::set<std::string> original_;
    Files download(const std::string& url,const std::string& commit,bool index);
    void read(const Blob& blob,const std::function<void(std::string_view)>& consume) const;
    std::map<std::string,Files> packages_;
    std::string path_;
    bool loaded_{},fetch_{};
    void load();
    void insert(const std::string& id,Files files);
public:
    void configure(std::string path,bool fetch,GitFetchOptions options);
    const auto& path() const { return path_; }
    std::string acquire(const std::string& specification,bool transitive,bool index=false);
    static void validate(const std::string& spec,bool transitive);
    std::optional<std::string> previous_index(const std::string& current) const;
    bool available(const std::string& spec) const;
    std::string source(const std::string& id,const std::string& file) const;
    bool contains(const std::string& id,const std::string& file) const;
    bool publish(const std::set<std::string>& selected);
};
void write_package_file(const std::string& path,const std::function<void(llvm::raw_fd_ostream&)>& write);
void publish_package_file(const std::string& path,const std::string& data);
}
