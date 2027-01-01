#pragma once
#include "lang/native.hpp"
#include "link_snapshot.hpp"
#include <functional>
namespace lang {
class SourceProject;
class PackageGraph;
struct LinkMetrics {
    std::string_view transport{"none"},report_transport{"none"};
    std::uint64_t archive_bytes{};
    std::optional<std::uint64_t> report_bytes{0},published_bytes{0};
};
void print_session_resources(std::size_t requests,bool ok,std::size_t semantic,std::size_t objects,
                             const LinkMetrics& link);
struct ExecutableSession {
    explicit ExecutableSession(std::size_t budget):objects(budget,true),budget(budget) {}
    ProcessObjectCache objects;
    std::size_t budget;
    std::optional<LinkSnapshot> publication;
    LinkSnapshot::Digest project_key{};
    ExecutionLimits process_limits{};
    std::size_t published_functions{};
    static std::size_t publication_cost(const LinkSnapshot& snapshot) {
        return snapshot.charge()+sizeof(project_key)+sizeof(process_limits)+sizeof(published_functions);
    }
    LinkMetrics link;
    std::size_t charged_bytes() const {return objects.charged_bytes()+(publication?publication_cost(*publication):0);}
    void clear() {objects.clear();publication.reset();}
};
struct BuildResult {bool reused{},linked{true}; std::size_t reused_functions{}, generated_functions{};};
BuildResult build_executable(const VerifiedModule&,const SourceProject&,ProcessSource source,const std::string& destination,
                             ExecutableSession* cache=nullptr,NativeOptions options={},bool profile=false);
using NativeProperty=std::function<void(const std::vector<Value>&)>;
NativeProperty build_native_property(const VerifiedModule&,const Function&,ProcessSource,ExecutionLimits);
using NativeTestSuite=std::function<std::string(std::size_t)>;
std::optional<LinkSnapshot::Digest> native_test_inputs(const SourceProject&,std::string_view file);
NativeTestSuite build_native_tests(const VerifiedModule&,std::span<const std::string_view>,
                                          ProcessSource,ExecutionLimits,ExecutableSession* receipt=nullptr);
void check_client_link(const VerifiedModule&,const SourceProject&,ProcessSource);
void build_mobile(bool android,const VerifiedModule&,std::string_view entry,const std::string& destination);
void build_component(const VerifiedModule&,std::string_view entry,ProcessSource source,const std::string& destination,bool trace=false);
void build_bundle(const std::string& destination,std::span<const std::string_view> specifications,SourceProject&,const PackageGraph*,bool specialize,ExecutionLimits limits={});
}
