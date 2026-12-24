#pragma once
#include "lang/mir.hpp"
#include "package_version.hpp"
#include "git_sources.hpp"
#include <filesystem>
#include <map>
#include <set>

namespace lang {
std::string read_package_text(const std::string& path,std::string_view kind);
std::size_t check_registry(const std::string& previous,const std::string& next);
class SourceProject;
struct ReleaseChecks {
    std::vector<std::string> targets,clients,test_clients;
};

struct Package {
    struct Dependency {
        std::string name;
        VersionRequirement requirement;
        std::string manifest,alias,resolved,release;
    };
    std::string name,directory,manifest,digest,snapshot,registry;
    Version version;
    std::string id() const { return name+"@"+version.text; }
    std::map<std::string,std::set<std::string>> modules;
    std::map<std::string,Dependency> dependencies;
};

// One snapshot per compilation. References remain valid during source assembly.
class PackageGraph {
    std::map<std::string,Package> packages_;
    std::map<std::string,std::string> manifests_,directories_;
    GitSources git_;
    PackageGraph()=default;
    struct Resolver;
    struct Pins {
        std::string header;
        std::map<std::pair<std::string,std::string>,std::string> edges;
    };
    std::string root_,lock_path_,index_;
    std::optional<std::map<std::string,std::string>> locked_sources_;
    std::string lock_header() const;
    std::string source_snapshot() const;
    std::optional<Pins> read_lock(bool required);
public:
    enum class Lock { Auto, Required, Refresh, Fetch, Update };
    explicit PackageGraph(const std::string& path,Lock mode=Lock::Auto,GitFetchOptions options={});
    static bool add_release(const std::string& path,const std::string& spec,GitFetchOptions options,
                            SourceProject& project,const ReleaseChecks& checks);
    bool fetch();
    const GitSources& git() const { return git_; }
    const auto& lock_path() const { return lock_path_; }
    void verify_source(const std::string& module,std::string_view contents) const;
    bool lock(bool check) const;
    static std::string digest(std::string_view contents);
    const Package& root() const { return packages_.at(root_); }
    const auto& manifests() const { return manifests_; }
    struct Resolution {
        const Package& provider;
        std::string module;
    };
    Resolution resolve(const Package& importer,const std::string& name,const Span&) const;
    void check_path(const Package& owner,const std::filesystem::path& file,const Span&) const;
};
}
