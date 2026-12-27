#pragma once
#include "lang/frontend.hpp"

namespace lang {
class PackageGraph;
class SourceProject {
    std::set<std::string> manifests_;
    // Replay the library's resolved imports when checking a client snapshot.
    std::map<std::pair<std::string,std::string>,std::string> package_imports_;
    std::map<std::string,std::string,std::less<>> sources_;
    std::string root_module_,root_file_;
    std::vector<std::string> tests_;
    std::string import_root_;
    std::set<std::string> client_modules_;
    std::map<std::string,std::string,std::less<>> local_files_;
    hir::Program assemble(const std::string& path,frontend::Limits limits,frontend::SourceUnit* cell,const SourceProject* previous=nullptr,
                          const SourceProject* library=nullptr,const PackageGraph* packages=nullptr,
                          bool release_client=false);
public:
    hir::Program load(const std::string& path,frontend::Limits limits,const PackageGraph* packages=nullptr);
    hir::Program load_release_client(const PackageGraph&,const std::string& path,frontend::Limits);
    hir::Program load_package_module(const PackageGraph& packages,const std::string& name,frontend::Limits limits);
    hir::Program load_client(const std::string& path,frontend::Limits limits,const SourceProject& library,
                             const SourceProject* previous=nullptr);
    static std::vector<std::string> standard_modules();
    static std::set<std::string> standard_exports(std::string_view module);
    static std::string import_root(const std::string& path);
    static void prepare_cell_imports(std::vector<frontend::Import>& incoming,
                                     const std::vector<frontend::Import>& active);
    hir::Program load_imports(frontend::SourceUnit imports,const SourceProject* previous,const std::string& root);
    bool same_sources(const SourceProject& other) const {
        return local_files_==other.local_files_ && sources_==other.sources_ && package_imports_==other.package_imports_;
    }
    std::string name_for_command(std::string_view name) const;
    void protect_output(std::string_view output) const;
    std::string_view source(std::string_view file) const;
    const auto& tests() const { return tests_; }
    const auto& client_modules() const { return client_modules_; }
    const auto& package_imports() const { return package_imports_; }
    const auto& local_files() const { return local_files_; }
    std::string_view root_module() const { return root_module_; }
    const auto& sources() const { return sources_; }
};
}
