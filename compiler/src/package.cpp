#include "package.hpp"
#include "sdk_metadata.hpp"
#include "release.hpp"
#include <llvm/Support/LockFileManager.h>
#include <llvm/Support/Error.h>
#include <algorithm>
#include <deque>
#include <sstream>

namespace lang {
namespace {
namespace fs=std::filesystem;
bool digit(char c) { return c>='0' && c<='9'; }
bool letter(char c) { return (c>='a' && c<='z') || (c>='A' && c<='Z'); }
bool valid_name(std::string_view text) {
    bool first=true;
    for (char c:text) {
        if (c=='.' && !first) {first=true;continue;}
        if (!letter(c) && c!='_' && (first || !digit(c))) return false;
        first=false;
    }
    return !first;
}
Package read_package(const fs::path& manifest,const std::string& snapshot,const GitSources& git) {
    auto path=manifest.string();
    auto contents=snapshot.empty()?read_package_text(path,"package manifest"):git.source(snapshot,"package.nlpkg");
    Package package;
    package.snapshot=snapshot;
    package.digest=PackageGraph::digest(contents);
    package.manifest=path;
    package.directory=manifest.parent_path().string();
    std::istringstream lines(std::move(contents));
    std::set<std::string> components;
    std::size_t line=0;
    auto error=[&](std::string reason) {
        return Diagnostic("E_PACKAGE",path+":"+std::to_string(line)+": "+reason);
    };
    for (std::string row;std::getline(lines,row);) {
        ++line;
        std::istringstream fields(row);
        std::string key,value,extra;
        if (!(fields>>key) || key.starts_with('#')) continue;
        if (key=="dependency") {
            std::string name,version,file;
            fields>>name>>version;
            auto requirement=VersionRequirement::parse(version);
            if (!requirement)
                throw error("expected dependency NAME VERSION RELATIVE_MANIFEST");
            std::string alias;
            if (auto split=name.find('=');split!=name.npos) {
                alias=name.substr(0,split);
                name.erase(0,split+1);
                if (!valid_name(alias) || alias.find('.')!=alias.npos || alias=="std")
                    throw error("invalid dependency alias '"+alias+"'");
            }
            if (!valid_name(name)) throw error("invalid dependency name '"+name+"'");
            std::getline(fields>>std::ws,file);
            auto end=file.find_last_not_of(" \t\r");
            if (end==file.npos || file.find('\0')!=file.npos || fs::path(file).has_root_path())
                throw error("expected a relative dependency manifest path");
            file.resize(end+1);
            auto binding=alias.empty()?name:alias;
            if (!package.dependencies.try_emplace(binding,Package::Dependency{name,std::move(*requirement),file,alias,{},{}}).second)
                throw error("duplicate dependency binding '"+binding+"'");
            continue;
        }
        if (!(fields>>value) || (fields>>extra)) throw error("expected a directive and one value");
        if (key=="registry") {
            if (!package.registry.empty() || !value.starts_with("git+"))
                throw error("expected one registry with a pinned Git source");
            package.registry=value;
        } else if (key=="package") {
            if (!package.name.empty() || !valid_name(value)) throw error("invalid or duplicate package name");
            package.name=value;
        } else if (key=="version") {
            auto version=Version::parse(value);
            if (!package.version.text.empty() || !version)
                throw error("expected one version MAJOR.MINOR.PATCH[-PRERELEASE][+BUILD]");
            package.version=std::move(*version);
        } else if (key=="module") {
            if (!valid_name(value) || value=="std" || value.starts_with("std.") ||
                !package.modules.try_emplace(value).second) throw error("invalid or duplicate module '"+value+"'");
        } else if (key=="component") {
            if (!valid_name(value) || value.find('.')==value.npos || !components.insert(value).second)
                throw error("expected a unique component module.function");
        } else throw error("unknown directive '"+key+"'");
    }
    if (package.name.empty() || package.version.text.empty())
        throw Diagnostic("E_PACKAGE",path+": expected package and version");
    for (const auto& entry:components) {
        auto pos=entry.rfind('.');
        auto module=package.modules.find(entry.substr(0,pos));
        if (module==package.modules.end()) throw Diagnostic("E_PACKAGE",path+": undeclared module for component '"+entry+"'");
        module->second.insert(entry.substr(pos+1));
    }
    return package;
}

using Registry=std::map<std::pair<std::string,std::string>,std::string>;

Registry parse_registry(const std::string& bytes) {
    Registry locations;
    std::istringstream input(bytes);
    std::string line;
    if (!std::getline(input,line) || line!=sdk::registry_header)
        throw Diagnostic("E_FETCH","unsupported registry index");
    for (std::size_t n=2;std::getline(input,line);++n) {
        std::istringstream fields(line);
        std::string name,text,source,extra;
        if (!(fields>>name) || name.starts_with('#')) continue;
        fields>>text>>source;
        auto version=Version::parse(text);
        if (!valid_name(name) || !version || !source.starts_with("git+https://") ||
            (fields>>extra) || !locations.emplace(std::pair{name,text},source).second)
            throw Diagnostic("E_FETCH","invalid or duplicate registry entry at line "+std::to_string(n));
        GitSources::validate(source,true);
    }
    return locations;
}

void check_extension(const Registry& previous,const Registry& next) {
    for (const auto& [key,source]:previous) {
        auto found=next.find(key);
        if (found==next.end() || found->second!=source)
            throw Diagnostic("E_REGISTRY",std::string(found==next.end()?"removed":"changed")+
                             " published release "+key.first+"@"+key.second);
    }
}

std::string read_index_file(const std::string& path,bool create=false) {
    std::error_code ec;
    auto status=fs::symlink_status(path,ec);
    if (create && status.type()==fs::file_type::not_found) return std::string(sdk::registry_header)+"\n";
    if (ec || !fs::is_regular_file(status))
        throw Diagnostic("E_IO","expected a regular registry index at '"+path+"'");
    return read_package_text(path,"registry index");
}

bool contains(const fs::path& directory,const fs::path& file) {
    return std::mismatch(directory.begin(),directory.end(),file.begin(),file.end()).first==directory.end();
}
}

std::size_t check_registry(const std::string& previous,const std::string& next) {
    auto before=parse_registry(read_index_file(previous));
    auto after=parse_registry(read_index_file(next));
    check_extension(before,after);
    return after.size()-before.size();
}

// The search is scoped to one graph construction. A replay visits edges in
// manifest binding order, reusing parsed files and sorted directory listings.
// Only catalog edges with more than one candidate need a choice point.
struct PackageGraph::Resolver {
    const std::optional<Pins>& pins;
    GitSources& git;
    std::map<std::string,Package> cache,selected;
    std::map<std::string,std::vector<Version>> catalogs;
    std::map<std::string,std::string> files,directories;
    std::set<std::string> pending;
    std::map<std::string,std::size_t> first_path;
    struct Choice { std::size_t index,count; };
    std::vector<Choice> choices;
    std::size_t depth{},split_depth{},best=SIZE_MAX;
    struct Pruned {};
    struct Unavailable {};
    std::string registry;
    std::map<std::string,std::vector<Version>> releases;
    Registry locations;
    bool updating;
    bool has_registry{};

    static void sort_versions(std::vector<Version>& options) {
        std::sort(options.begin(),options.end(),[](const Version& a,const Version& b) {
            const int order=a.compare(b);
            return order?order>0:a.text<b.text;
        });
    }

    void read_index(const std::string& spec) {
        if (!registry.empty()) return;
        registry=git.acquire(spec,false,true);
        const auto& bytes=git.source(registry,"registry.nlindex");
        set_registry(parse_registry(bytes));
        if (updating) {
            if (auto old=git.previous_index(registry)) check_extension(parse_registry(*old),locations);
        }
    }

    void set_registry(Registry entries) {
        has_registry=true;
        locations=std::move(entries);
        for (const auto& [key,_]:locations)
            releases[key.first].push_back(*Version::parse(key.second));
        for (auto& [_,options]:releases) sort_versions(options);
    }

    Resolver(const std::optional<Pins>& locked,GitSources& sources,bool update):pins(locked),git(sources),updating(update) {}

    const std::vector<Version>& versions(const fs::path& directory) {
        auto key=directory.string();
        if (auto found=catalogs.find(key);found!=catalogs.end()) return found->second;
        std::error_code ec;
        std::vector<Version> options;
        for (fs::directory_iterator it(directory,ec),end;!ec && it!=end;it.increment(ec)) {
            auto version=Version::parse(it->path().filename().string());
            if (version && it->is_directory(ec)) options.push_back(std::move(*version));
        }
        if (ec) throw Diagnostic("E_IO","cannot read package catalog '"+key+"'");
        sort_versions(options);
        return catalogs.emplace(key,std::move(options)).first->second;
    }

    std::string choose(const fs::path& directory,const std::string& parent,const std::string& binding,
                       const Package::Dependency& dep) {
        if (pins) {
            auto edge=pins->edges.find({parent,binding});
            if (edge==pins->edges.end() || !edge->second.starts_with(dep.name+"@"))
                throw Diagnostic("E_LOCK","package graph differs at '"+parent+"' binding '"+binding+"'");
            auto pinned=Version::parse(edge->second.substr(dep.name.size()+1));
            if (!pinned || !dep.requirement.accepts(*pinned))
                throw Diagnostic("E_LOCK","invalid pinned version for '"+dep.name+"'");
            return pinned->text;
        }
        std::vector<const Version*> matches;
        for (const auto& option:directory.empty()?releases[dep.name]:versions(directory))
            if (dep.requirement.accepts(option)) matches.push_back(&option);
        if (matches.empty()) {
            auto from=directory.empty()?"the registry":"'"+directory.string()+"'";
            throw Diagnostic("E_PACKAGE","no version of '"+dep.name+"' matches "+dep.requirement.text()+" in "+from);
        }
        if (matches.size()==1) return matches.front()->text;
        if (depth==choices.size()) choices.push_back({0,matches.size()});
        return matches.at(choices.at(depth++).index)->text;
    }

    bool advance() {
        choices.resize(depth);
        while (!choices.empty()) {
            auto& last=choices.back();
            if (++last.index<last.count) return true;
            choices.pop_back();
        }
        return false;
    }

    // Frames retain stable references into selected, which is a std::map.
    // Finish each dependency before choosing the next one so that choice
    // order, diagnostics and backtracking match manifest binding order.
    struct Frame {
        Package& package;
        std::string id;
        std::size_t path_depth;
        decltype(Package::dependencies)::iterator next;
        std::string chosen;
    };

    std::string enter(std::deque<Frame>& stack,const fs::path& file,std::size_t path_depth,
                      const std::string& snapshot,const std::string& expected) {
        std::error_code ec;
        auto manifest=snapshot.empty()?fs::canonical(file,ec):file;
        if (snapshot.empty() && (ec || !fs::is_regular_file(manifest,ec)))
            throw Diagnostic("E_IO","cannot open package manifest '"+file.string()+"'");
        const auto key=manifest.string();
        auto check_release=[&](const std::string& actual) {
            if (!expected.empty() && actual!=expected)
                throw Diagnostic("E_FETCH","registry release does not match "+expected+", found "+actual);
        };
        if (auto found=files.find(key);found!=files.end()) {
            check_release(found->second);
            if (pending.contains(key)) throw Diagnostic("E_PACKAGE","cyclic dependency on package '"+found->second+"'");
            return found->second;
        }
        auto cached=cache.find(key);
        if (cached==cache.end()) {
            cached=cache.emplace(key,read_package(manifest,snapshot,git)).first;
        }
        const auto& package=cached->second;
        if (!package.registry.empty()) {
            if (!pending.empty()) throw Diagnostic("E_FETCH","only the root manifest can declare a registry");
            read_index(package.registry);
        }
        const auto id=package.id();
        check_release(id);
        if (auto existing=selected.find(id);existing!=selected.end())
            throw Diagnostic("E_PACKAGE","conflicting manifests for package '"+id+"': '"+existing->second.manifest+"' and '"+key+"'");
        auto [directory,inserted]=directories.emplace(package.directory,id);
        if (!inserted)
            throw Diagnostic("E_PACKAGE","packages '"+directory->second+"' and '"+id+"' share a source directory");
        files.emplace(key,id);
        pending.insert(key);
        // An improvement must change at least one path bringing in a
        // duplicate. Later, unrelated choices can be skipped entirely.
        auto [first,unique]=first_path.emplace(package.name,path_depth);
        if (!unique) split_depth=std::max({split_depth,first->second,path_depth});
        auto& current=selected.emplace(id,package).first->second;
        // The extra version count can only increase as we follow edges.
        if (selected.size()-first_path.size()>=best) throw Pruned{};
        stack.push_back({current,id,path_depth,current.dependencies.begin(),{}});
        return id;
    }

    std::string visit(const fs::path& file,const std::string& snapshot) {
        std::deque<Frame> stack;
        auto root=enter(stack,file,0,snapshot,{});
        while (!stack.empty()) {
            auto& frame=stack.back();
            auto& current=frame.package;
            const auto& id=frame.id;
            if (frame.next==current.dependencies.end()) {
                pending.erase(current.manifest);
                stack.pop_back();
                continue;
            }
            auto& [binding,dep]=*frame.next;
            auto& chosen=frame.chosen;
            if (!dep.resolved.empty()) {
                const auto& linked=selected.at(dep.resolved);
                if (!chosen.empty() && linked.version.text!=chosen)
                    throw Diagnostic(pins?"E_LOCK":"E_PACKAGE","catalog version '"+chosen+"' differs from '"+linked.version.text+"' in '"+linked.manifest+"'");
                if (linked.name!=dep.name || !dep.requirement.accepts(linked.version))
                    throw Diagnostic("E_PACKAGE","package '"+id+"' requires "+dep.name+" "+dep.requirement.text()+
                                     ", found "+linked.name+" "+linked.version.text+" in '"+linked.manifest+"'");
                if (linked.modules.empty())
                    throw Diagnostic("E_PACKAGE","dependency '"+dep.resolved+"' has no public modules");
                ++frame.next;
                chosen.clear();
                continue;
            }
            std::error_code ec;
            auto path=fs::path(current.directory)/dep.manifest;
            const auto prior_depth=depth;
            std::string revision;
            if (dep.manifest.starts_with("git+")) {
                revision=git.acquire(dep.manifest,!current.snapshot.empty());
                path=fs::path(git.path())/revision/"package.nlpkg";
            } else if (dep.manifest=="registry") {
                if (!has_registry) throw Diagnostic("E_PACKAGE","missing registry in root manifest");
                chosen=choose({},id,binding,dep);
                auto entry=locations.find({dep.name,chosen});
                if (entry==locations.end()) throw Diagnostic("E_LOCK","missing registry release "+dep.name+"@"+chosen);
                dep.release=entry->second;
                // Offline replay may encounter rejected candidates pruned by fetch.
                if (!pins && !git.available(dep.release)) throw Unavailable{};
                revision=git.acquire(dep.release,true);
                path=fs::path(git.path())/revision/"package.nlpkg";
            } else if (!current.snapshot.empty()) {
                throw Diagnostic("E_FETCH","Git package '"+id+"' cannot import host paths");
            } else if (fs::is_directory(path,ec)) {
                chosen=choose(path,id,binding,dep);
                path=path/chosen/"package.nlpkg";
                if (pins && !fs::is_regular_file(path,ec))
                    throw Diagnostic("E_LOCK","pinned package '"+dep.name+"@"+chosen+"' is unavailable");
            }
            dep.resolved=enter(stack,path,prior_depth==depth?frame.path_depth:depth,revision,
                               dep.release.empty()?"":dep.name+"@"+chosen);
        }
        return root;
    }

    void solve(const fs::path& path,PackageGraph& graph,const std::string& snapshot={}) {
        std::optional<Diagnostic> first;
        do {
            selected.clear();
            files.clear();
            directories.clear();
            pending.clear();
            first_path.clear();
            depth=split_depth=0;
            try {
                auto id=visit(path,snapshot);
                best=selected.size()-first_path.size();
                graph.index_=registry;
                graph.root_=std::move(id);
                graph.packages_=std::move(selected);
                graph.manifests_=std::move(files);
                graph.directories_=std::move(directories);
                if (best==0) return;
                depth=split_depth;
            } catch (const Unavailable&) {
                if (!first) first.emplace("E_FETCH","missing registry release; run new-lang fetch <manifest>");
            } catch (const Pruned&) {
                depth=split_depth;
            } catch (const Diagnostic& d) {
                if (d.code!="E_PACKAGE" && d.code!="E_IO") throw;
                if (!first) first.emplace(d);
            }
        } while (advance());
        if (graph.packages_.empty()) throw *first;
    }
};

bool PackageGraph::add_release(const std::string& path,const std::string& spec,GitFetchOptions options,
                               SourceProject& project,const ReleaseChecks& checks) {
    if (fs::path(path).filename()!="registry.nlindex")
        throw Diagnostic("E_REGISTRY","expected a registry.nlindex destination");
    PackageGraph graph;
    auto& git=graph.git_;
    git.configure({},true,std::move(options));
    const auto revision=git.acquire(spec,true);
    const auto manifest=fs::path(revision)/"package.nlpkg";
    auto package=read_package(manifest,revision,git);
    if (!package.registry.empty() || package.modules.empty())
        throw Diagnostic("E_REGISTRY","release needs public modules and cannot declare a registry");
    for (const auto& [name,_]:package.modules) {
        auto file=name;
        std::replace(file.begin(),file.end(),'.','/');
        if (!git.contains(revision,file+".lang"))
            throw Diagnostic("E_REGISTRY","missing public module '"+name+"'");
    }
    for (const auto& [_,dep]:package.dependencies)
        if (dep.manifest!="registry") GitSources::validate(dep.manifest,true);

    auto bytes=read_index_file(path,true);
    auto entries=parse_registry(bytes);
    auto existing=entries.find({package.name,package.version.text});
    const bool unchanged=existing!=entries.end();
    if (unchanged && existing->second!=spec)
        throw Diagnostic("E_REGISTRY","changed published release "+package.id());
    // Check exactly the selected Git snapshot against the unpublished local index.
    const std::optional<Pins> no_pins;
    Resolver resolver(no_pins,git,false);
    resolver.set_registry(std::move(entries));
    resolver.cache.emplace(manifest.string(),std::move(package));
    resolver.solve(manifest,graph,revision);
    graph.source_snapshot();
    verify_release_modules(graph,project,checks);

    // Serialize local writers only after the network request completes.
    llvm::LockFileManager lock(path);
    auto acquired=lock.tryLock();
    if (!acquired) throw Diagnostic("E_IO","cannot lock index: "+llvm::toString(acquired.takeError()));
    if (!*acquired) throw Diagnostic("E_IO","registry index is busy");
    if (read_index_file(path,true)!=bytes)
        throw Diagnostic("E_REGISTRY","registry changed during verification; retry registry-add");
    if (unchanged) return false;
    if (bytes.back()!='\n') bytes+='\n';
    bytes+=graph.root().name+" "+graph.root().version.text+" "+spec+"\n";
    parse_registry(bytes);
    publish_package_file(path,bytes);
    return true;
}

PackageGraph::PackageGraph(const std::string& path,Lock mode,GitFetchOptions options) {
    std::error_code ec;
    auto manifest=fs::canonical(path,ec);
    if (ec || !fs::is_regular_file(manifest,ec))
        throw Diagnostic("E_IO","cannot open package manifest '"+path+"'");
    lock_path_=manifest.string()+".lock";
    std::optional<Pins> pins;
    if (mode!=Lock::Refresh && mode!=Lock::Update) pins=read_lock(mode==Lock::Required);
    git_.configure(manifest.string()+".sources",mode==Lock::Fetch || mode==Lock::Update,std::move(options));
    Resolver(pins,git_,mode==Lock::Update).solve(manifest,*this);
    if (manifests_.contains(git_.path())) throw Diagnostic("E_PACKAGE","source store conflicts with a manifest");
    if (manifests_.contains(lock_path_)) throw Diagnostic("E_PACKAGE","lock path conflicts with a manifest");
    if (pins && pins->header!=lock_header())
        throw Diagnostic("E_LOCK","package graph differs from '"+lock_path_+"'");
}

bool PackageGraph::fetch() {
    std::set<std::string> selected;
    for (const auto& [_,package]:packages_) if (!package.snapshot.empty()) selected.insert(package.snapshot);
    if (!index_.empty()) selected.insert(index_);
    if (locked_sources_) lock(true);
    else source_snapshot();
    return git_.publish(selected);
}

PackageGraph::Resolution PackageGraph::resolve(const Package& importer,const std::string& name,const Span& at) const {
    const Package* selected=nullptr;
    std::string module;
    for (const auto& [_,dependency]:importer.dependencies) {
        std::string_view spelling=name;
        if (!dependency.alias.empty()) {
            if (!spelling.starts_with(dependency.alias) || spelling.size()<=dependency.alias.size() ||
                spelling[dependency.alias.size()]!='.') continue;
            spelling.remove_prefix(dependency.alias.size()+1);
        }
        const auto& candidate=packages_.at(dependency.resolved);
        if (!candidate.modules.contains(std::string(spelling))) continue;
        if (selected) throw Diagnostic("E_PACKAGE","ambiguous module '"+name+"' provided by '"+
                                       selected->id()+"' and '"+candidate.id()+"'",at);
        selected=&candidate;
        module=spelling;
    }
    if (!selected) return {importer,name};
    std::string relative=name;
    std::replace(relative.begin(),relative.end(),'.','/');
    std::error_code ec;
    bool local=importer.snapshot.empty()?fs::exists(fs::path(importer.directory)/(relative+".lang"),ec):
        git_.contains(importer.snapshot,relative+".lang");
    if (ec) throw Diagnostic("E_IO","cannot check local module '"+name+"'",at);
    if (local || importer.modules.contains(name))
        throw Diagnostic("E_PACKAGE","local module '"+name+"' conflicts with dependency '"+selected->name+"'",at);
    return {*selected,std::move(module)};
}

void PackageGraph::check_path(const Package& owner,const fs::path& file,const Span& at) const {
    if (!contains(owner.directory,file))
        throw Diagnostic("E_PACKAGE","source '"+file.string()+"' is outside package '"+owner.name+"'",at);
    const fs::path root(owner.directory);
    for (auto dir=file.parent_path();!dir.empty();) {
        if (auto found=directories_.find(dir.string());
            found!=directories_.end() && &packages_.at(found->second)!=&owner)
            throw Diagnostic("E_PACKAGE","source '"+file.string()+"' belongs to nested package '"+found->second+"'",at);
        if (dir==root) break;
        auto parent=dir.parent_path();
        if (parent==dir) break;
        dir=std::move(parent);
    }
}
}
