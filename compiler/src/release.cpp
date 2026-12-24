#include "release.hpp"
#include "test_runner.hpp"
#include "aot_build.hpp"
#include "lang/native.hpp"
#include "component_internal.hpp"
#include "package.hpp"
#include <iostream>

namespace lang {
namespace {
enum class Change { None, Prerelease, Patch, Minor, Major };
Change increase(const Version& old,const Version& next) {
    if (next.compare(old)<=0) return Change::None;
    if (old.parts==next.parts) return Change::Prerelease;
    if (old.parts[0]!=next.parts[0]) return Change::Major;
    return old.parts[1]!=next.parts[1]?Change::Minor:Change::Patch;
}
struct Module {
    SourceProject project;
    hir::PublicApi api;
    std::map<std::string,detail::ComponentAbi> components;
};
Module inspect(const PackageGraph& graph,const std::string& name,SourceProject& project,
               const std::vector<std::string>& targets={}) {
    const auto& package=graph.root();
    project=SourceProject{};
    const auto limits=frontend::local_input;
    auto program=project.load_package_module(graph,name,limits);
    auto [api,verified]=hir::inspect_module(program,name,{limits.numeric,limits.nesting});
    if (api.exports.empty()) throw Diagnostic("E_PACKAGE","module '"+name+"' has no public declarations");
    Module result;
    for (const auto& member:package.modules.at(name)) {
        auto id=project.name_for_command(member);
        if (!api.exports.contains(id)) throw Diagnostic("E_PACKAGE","component '"+id+"' must be public");
        result.components.try_emplace(id,verified.function(id));
    }
    if (!targets.empty()) {
        std::vector<std::string_view> roots;
        for (const auto& fn:verified.get().functions)
            if (api.items.contains(fn.name)) roots.push_back(fn.name);
        for (const auto& target:targets) {
            auto bytes=emit_library_probe(verified,roots,NativeOptions{target});
            std::cout<<"Native check "<<name<<" ("<<(target.empty()?"host":target)<<"): "
                     <<roots.size()<<" roots, "<<bytes.size()<<" object bytes\n";
        }
    }
    result.project=std::move(project);
    result.api=std::move(api);
    return result;
}
}

void verify_release_modules(const PackageGraph& graph,SourceProject& project,const ReleaseChecks& checks) {
    for (const auto& [name,_]:graph.root().modules) inspect(graph,name,project,checks.targets);
    for (const auto& path:checks.test_clients) {
        project=SourceProject{};
        const auto limits=frontend::local_input;
        auto program=project.load_release_client(graph,path,limits);
        auto module=hir::compile(program,{limits.numeric,limits.nesting});
        if (project.tests().empty()) throw Diagnostic("E_TEST","no @test functions in '"+path+"'");
        for (const auto& name:project.tests()) {
            run_test(project,module,name);
            std::cout<<"PASS "<<path<<" "<<name<<'\n';
        }
    }
    for (const auto& path:checks.clients) {
        project=SourceProject{};
        const auto limits=frontend::local_input;
        auto program=project.load_release_client(graph,path,limits);
        auto module=hir::compile(program,{limits.numeric,limits.nesting});
        std::vector<ProcessSourceFile> dependencies;
        for (const auto& [file,text]:project.sources()) if (file!=path) dependencies.push_back({file,text});
        const ProcessSource source{path,project.source(path),dependencies};
        for (const auto& target:checks.targets) {
            if (target.empty()) {
                check_client_link(module,project,source);
                std::cout<<"Linked client "<<path<<" (host)\n";
            } else {
                auto artifact=emit_process_object(module,NativeOptions{target},source);
                std::cout<<"Compiled client "<<path<<" ("<<target<<"): "<<artifact.object.size()<<" object bytes\n";
            }
        }
    }
}

void compare_clients(const SourceProject& baseline,const SourceProject& candidate,const std::vector<std::string>& clients,
                     hir::ApiComparison& comparison,SourceProject& project,ApiDiagnostic report) {
    const auto limits=frontend::local_input;
    hir::Limits semantic{limits.numeric,limits.nesting};
    for (const auto& file:clients) {
        if (clients.size()>1) std::cout<<"CLIENT file "<<file<<"\n";
        auto load_client=[&](const SourceProject& library,const SourceProject* previous) {
            project=SourceProject{};
            auto program=project.load_client(file,limits,library,previous);
            return hir::public_api(program,std::string(library.root_module()),semantic,project.client_modules());
        };
        bool baseline_ok=false;
        try {
            auto old_client=load_client(baseline,nullptr);
            baseline_ok=true;
            auto original=std::move(project);
            auto new_client=load_client(candidate,&original);
            comparison.compare_client(old_client,new_client,std::cout);
        } catch (const Diagnostic& d) {
            if (d.code=="E_INTERNAL" || d.code=="E_HIR") throw;
            if (!baseline_ok || d.code=="E_IO" || d.code=="E_LIMIT" || d.code=="E_API_CONFLICT")
                comparison.invalid=true;
            else {
                std::cout<<"BREAK candidate rejected the baseline client\n";
                comparison.breaking=true;
            }
            report(d,project);
        }
    }
}

int check_release(const std::string& baseline,const std::string& candidate,const ReleaseClients& clients,
                  SourceProject& project,ApiDiagnostic report) {
    PackageGraph previous(baseline),replacement(candidate);
    const auto& before=previous.root();
    const auto& after=replacement.root();
    if (before.modules.empty() || after.modules.empty())
        throw Diagnostic("E_PACKAGE","release comparison requires at least one public module per package");
    if (before.name!=after.name) throw Diagnostic("E_PACKAGE","package name changed from '"+before.name+"' to '"+after.name+"'");
    for (const auto& [module,_]:clients)
        if (!before.modules.contains(module) || !after.modules.contains(module))
            throw Diagnostic("E_PACKAGE","client requires module '"+module+"' in both manifests");
    bool breaking=false,added=false,review=false,invalid=false;
    for (const auto& [name,_]:before.modules) {
        auto old=inspect(previous,name,project);
        if (!after.modules.contains(name)) {
            std::cout<<"BREAK removed module "<<name<<"\n";
            breaking=true;
            continue;
        }
        auto next=inspect(replacement,name,project);
        hir::ApiComparison comparison;
        if (auto it=clients.find(name);it!=clients.end())
            compare_clients(old.project,next.project,it->second,comparison,project,report);
        comparison.finish(old.api,next.api,std::cout);
        invalid|=comparison.invalid;
        breaking|=comparison.breaking;
        review|=comparison.review;
        added|=comparison.added;
        for (const auto& [id,abi]:old.components) {
            auto found=next.components.find(id);
            if (found==next.components.end()) {
                std::cout<<"BREAK removed component "<<id<<"\n";
                breaking=true;
            } else {
                const auto& replacement=found->second;
                if (!abi.accepts(replacement.entry.args_bytes,replacement.entry.result_bytes,replacement.contract)) {
                    std::cout<<"BREAK component "<<id<<"  packed component contract changed\n";
                    breaking=true;
                }
            }
        }
        for (const auto& [id,_]:next.components) if (!old.components.contains(id)) {
            std::cout<<"ADD component "<<id<<"\n";
            added=true;
        }
    }
    for (const auto& [name,_]:after.modules) if (!before.modules.contains(name)) {
        inspect(replacement,name,project);
        std::cout<<"ADD module "<<name<<"\n";
        added=true;
    }
    if (invalid) return 1;
    const auto actual=increase(before.version,after.version);
    // A preview may evolve into another preview or the final release of
    // the same series. Stable baselines still require the normal bump.
    const bool preview=!before.version.prerelease.empty() && before.version.parts==after.version.parts;
    const auto required=preview?Change::Prerelease:breaking?(before.version.parts[0]=="0"?Change::Minor:Change::Major):
                        added?Change::Minor:Change::Patch;
    const char* level=preview?"later prerelease or final":required==Change::Major?"major":required==Change::Minor?"minor":"patch";
    std::cout<<"RELEASE "<<before.name<<" "<<before.version.text<<" -> "<<after.version.text
             <<"  minimum "<<level<<"\n";
    if (actual<required) {
        std::cout<<"REJECT "<<(actual==Change::None?"version must increase":"version increase is insufficient")<<"\n";
        return 3;
    }
    if (review) {
        std::cout<<"REVIEW unresolved API changes\n";
        return 4;
    }
    std::cout<<"OK: version covers detected changes\n";
    return 0;
}
}
