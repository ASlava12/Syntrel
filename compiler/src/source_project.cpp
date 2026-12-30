#include <span>
#include "standard_sources.hpp"
#include "source_project.hpp"
#include "spelling_hint.hpp"
#include "package.hpp"
#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sys/stat.h>

namespace lang {
namespace {
namespace fs=std::filesystem;

// Package selection and qualified imports must share one module identity.
void normalize_standard_import(frontend::Import& item) {
    if (item.module.text!="std" || !item.member) return;
    auto qualified="std."+item.member->text;
    if (standard_source(qualified).empty()) return;
    item.module={std::move(qualified),item.member->span};
    item.member.reset();
}

void normalize_imports(frontend::SourceUnit& unit,std::string_view file) {
    // Literal support is a dependency without a source-visible binding.
    if (unit.map_literal && file!="<std.collections>")
        unit.imports.push_back({{"std.collections",*unit.map_literal},{},{"<map-literal>",*unit.map_literal}});
    for (auto& item:unit.imports) normalize_standard_import(item);
}

std::string read_source(const std::string& path,std::size_t max) {
    std::ifstream input(path,std::ios::binary);
    if (!input) throw Diagnostic("E_IO","cannot open source '"+path+"'",{path,0,0});
    std::string result;
    // A hint only. The file may grow, shrink or report no usable size.
    std::error_code ec;
    const auto hint=fs::file_size(path,ec);
    // Do not eagerly allocate the full reported size of a sparse file.
    if (!ec && hint<=max) result.reserve(std::min<std::uintmax_t>(hint,4*1024*1024));
    max=std::min(max,result.max_size());
    char buffer[8192];
    while (input.read(buffer,sizeof buffer) || input.gcount()) {
        auto size=static_cast<std::size_t>(input.gcount());
        if (size>max-result.size()) throw Diagnostic("E_LIMIT","source byte budget exhausted",{path,0,0});
        result.append(buffer,size);
    }
    if (input.bad()) throw Diagnostic("E_IO","cannot read source '"+path+"'",{path,0,0});
    return result;
}

std::string module_file(std::string relative) {
    std::replace(relative.begin(),relative.end(),'.','/');
    return relative+".lsyn";
}

fs::path import_file(const fs::path& directory,const frontend::SourceName& module) {
    const auto spelling=directory/module_file(module.text);
    std::error_code ec;
    auto path=fs::canonical(spelling,ec);
    if (ec || !fs::is_regular_file(path,ec))
        throw Diagnostic("E_IMPORT","cannot load module '"+module.text+"' from '"+spelling.string()+"'",module.span);
    const auto [base,_]=std::mismatch(directory.begin(),directory.end(),path.begin(),path.end());
    if (base!=directory.end()) throw Diagnostic("E_IMPORT","module source is outside the root source directory",module.span);
    return path;
}

struct Unit {
    std::string file;
    frontend::SourceUnit source;
    const Package* owner{};
};

void note_name(std::map<std::string,Span,std::less<>>& names,const std::string& name,const Span& at) {
    auto [first,inserted]=names.emplace(name,at);
    if (!inserted) {
        const auto& previous=first->second;
        // Offsets are comparable only within one source, never across REPL cells.
        auto later=at.file!=previous.file || at.begin>=previous.begin;
        throw Diagnostic("E_NAME","conflicting file-scope name '"+name+"'",later?at:previous,
                         {{"first declaration",later?previous:at}});
    }
}

void root_bindings(const hir::Program& program,std::map<std::string,Span,std::less<>>& names) {
    auto pattern=[&](auto&& self,const hir::BindingPattern& node)->void {
        if (!node.name.empty() && node.name!="_") note_name(names,node.name,node.span);
        for (const auto& child:node.elements) self(self,child);
    };
    for (const auto& stmt:program.script_body) {
        const bool binding=stmt.kind==hir::StmtKind::Val || stmt.kind==hir::StmtKind::Var ||
            (stmt.kind==hir::StmtKind::Match && (stmt.match_mode==hir::MatchMode::Val || stmt.match_mode==hir::MatchMode::Var));
        if (!binding) continue;
        if (stmt.pattern) pattern(pattern,*stmt.pattern);
        else note_name(names,stmt.name,stmt.span);
    }
}

template<class T> void append(std::vector<T>& target,std::vector<T>& source) {
    target.insert(target.end(),std::make_move_iterator(source.begin()),std::make_move_iterator(source.end()));
}
}

// Visit each dependency's public modules and the private sources they
// import. Transitive packages have their own roots in the same graph.
std::string PackageGraph::source_snapshot() const {
    std::string records;
    const auto limits=frontend::local_input;
    for (const auto& [id,package]:packages_) {
        if (id==root_) continue;
        std::set<std::string> seen;
        std::deque<std::string> pending;
        auto enqueue=[&](const std::string& module) {
            if (!seen.insert(module).second) return;
            pending.push_back(module);
        };
        for (const auto& [module,_]:package.modules) enqueue(module);
        while (!pending.empty()) {
            auto module=std::move(pending.front());
            pending.pop_front();
            const auto leaf=module_file(module);
            auto file=package.snapshot.empty()?import_file(package.directory,{module,{}}):fs::path(package.directory)/leaf;
            if (package.snapshot.empty()) check_path(package,file,{});
            auto maximum=limits.source_bytes;
            auto bytes=package.snapshot.empty()?read_source(file.string(),maximum):git_.source(package.snapshot,leaf);
            if (bytes.size()>maximum) throw Diagnostic("E_LIMIT","source byte budget exhausted");
            verify_source(id+"/"+module,bytes);
            auto unit=frontend::parse_source_unit(bytes,file.string(),limits);
            if (unit.module && unit.module->text!=module)
                throw Diagnostic("E_MODULE","module header must match '"+module+"'",unit.module->span);
            if (unit.program.script_span)
                throw Diagnostic("E_MODULE","imported modules must contain declarations only",*unit.program.script_span);
            records+="source "+id+"/"+module+" "+digest(bytes)+"\n";
            normalize_imports(unit,file.string());
            for (const auto& item:unit.imports) {
                if (!standard_source(item.module.text).empty()) continue;
                auto target=resolve(package,item.module.text,item.module.span);
                if (&target.provider==&package) enqueue(target.module);
            }
        }
    }
    return records;
}

hir::Program SourceProject::load(const std::string& path,frontend::Limits limits,const PackageGraph* packages) {
    return assemble(path,limits,nullptr,nullptr,nullptr,packages);
}

hir::Program SourceProject::load_release_client(const PackageGraph& graph,const std::string& path,frontend::Limits limits) {
    auto program=assemble(path,limits,nullptr,nullptr,nullptr,&graph,true);
    if (package_imports_.empty())
        throw Diagnostic("E_REGISTRY","client must import a public module of "+graph.root().id(),{path,0,0});
    return program;
}

hir::Program SourceProject::load_package_module(const PackageGraph& packages,const std::string& name,frontend::Limits limits) {
    const auto& root=packages.root();
    auto file=root.snapshot.empty()?import_file(root.directory,{name,{}}):fs::path(root.directory)/module_file(name);
    auto program=assemble(file.string(),limits,nullptr,nullptr,nullptr,&packages);
    if (root_module_!=name)
        throw Diagnostic("E_PACKAGE","expected module '"+name+"' in '"+file.string()+"'");
    return program;
}

std::vector<std::string> SourceProject::standard_modules() {
    std::vector<std::string> modules;
    for (auto& item:standard_sources) modules.emplace_back(item.first);
    return modules;
}

std::set<std::string> SourceProject::standard_exports(std::string_view module) {
    auto source=standard_source(module);
    if (source.empty()) return {};
    return frontend::parse_source_unit(source,"<"+std::string(module)+">").exported;
}
std::string SourceProject::import_root(const std::string& path) {
    std::error_code ec;
    auto root=fs::canonical(path,ec);
    if (ec || !fs::is_directory(root,ec))
        throw Diagnostic("E_IMPORT","cannot open REPL project directory '"+path+"'");
    return root.string();
}

void SourceProject::prepare_cell_imports(std::vector<frontend::Import>& incoming,
                                         const std::vector<frontend::Import>& active) {
    if (incoming.empty()) return;
    // Keep diagnostics for duplicate names inside the new cell. Only imports
    // already committed by an earlier cell may be reused.
    std::map<std::string,Span,std::less<>> names;
    for (auto& item:incoming) {
        note_name(names,item.local.text,item.local.span);
        normalize_standard_import(item);
    }
    std::map<std::string_view,const frontend::Import*> previous;
    for (const auto& item:active) previous.emplace(item.local.text,&item);
    std::erase_if(incoming,[&](const frontend::Import& item) {
        auto found=previous.find(item.local.text);
        if (found==previous.end()) return false;
        const auto& prior=*found->second;
        return prior.module.text==item.module.text && prior.member.has_value()==item.member.has_value() &&
               (!item.member || prior.member->text==item.member->text);
    });
}

hir::Program SourceProject::load_imports(frontend::SourceUnit imports,const SourceProject* previous,const std::string& root) {
    import_root_=root;
    return assemble("<repl>",frontend::local_input,&imports,previous);
}

hir::Program SourceProject::load_client(const std::string& path,frontend::Limits limits,
                                        const SourceProject& library,const SourceProject* previous) {
    auto program=assemble(path,limits,nullptr,previous,&library);
    if (!local_files_.contains(library.root_module_))
        throw Diagnostic("E_API","client does not import module '"+library.root_module_+"'",{path,0,0});
    return program;
}

hir::Program SourceProject::assemble(const std::string& path,frontend::Limits limits,frontend::SourceUnit* cell,const SourceProject* previous,
                                     const SourceProject* library,const PackageGraph* packages,bool release_client) {
    sources_.clear();
    local_files_.clear();
    root_module_.clear();
    tests_.clear();
    root_file_=path;
    client_modules_.clear();
    std::error_code ec;
    // A client sees only the candidate as its direct dependency. The candidate
    // and its dependencies continue to resolve against the prepared snapshots.
    std::optional<Package> client;
    const Package* owner=packages?&packages->root():nullptr;
    if (release_client) {
        client.emplace();
        client->name="<client>";
        client->dependencies[owner->name].resolved=owner->id();
        owner=&*client;
    }
    const bool remote=owner && !owner->snapshot.empty();
    auto physical=cell?fs::path{}:remote?fs::path(path):fs::canonical(path,ec);
    if (!cell && !remote && (ec || !fs::is_regular_file(physical,ec))) throw Diagnostic("E_IO","cannot open source '"+path+"'",{path,0,0});
    auto directory=cell?fs::path(import_root_):physical.parent_path();
    if (client) client->directory=directory.string();
    manifests_.clear();
    package_imports_.clear();
    if (packages) {
        packages->check_path(*owner,physical,{path,0,0});
        manifests_.insert(packages->lock_path());
        manifests_.insert(packages->git().path());
        for (const auto& [manifest,_]:packages->manifests()) manifests_.insert(manifest);
    }
    auto parse=[&](const std::string& file,std::optional<std::string> contents={},const std::string* dependency=nullptr) {
        frontend::SourceUnit unit;
        if (cell && file==path) unit=std::move(*cell);
        else {
            auto maximum=limits.source_bytes;
            if (contents && contents->size()>maximum) throw Diagnostic("E_LIMIT","source byte budget exhausted",{file,0,0});
            auto [it,_]=sources_.emplace(file,contents?std::move(*contents):read_source(file,maximum));
            if (dependency) packages->verify_source(*dependency,it->second);
            unit=frontend::parse_source_unit(it->second,file,limits);
        }
        if (contents && (file=="<std.riscv_virt>" || file=="<std.atomic>")) {
            struct Bridge { std::string_view name,primitive; hir::ExprKind kind; };
            static constexpr Bridge atomics[]={
                {"read_word","atomic_load",hir::ExprKind::AtomicLoad},
                {"write_word","atomic_store",hir::ExprKind::AtomicStore},
                {"add_word","atomic_add",hir::ExprKind::AtomicAdd},
                {"swap_word","atomic_swap",hir::ExprKind::AtomicSwap},
                {"cas_word","atomic_cas",hir::ExprKind::AtomicCas},
            };
            static constexpr Bridge devices[]={
                {"line_status","uart_status",hir::ExprKind::VirtUartStatus},
                {"receive","uart_read",hir::ExprKind::VirtUartRead},
                {"read_batch","batch_ecall",hir::ExprKind::VirtUserBatch},
                {"read_console","read_ecall",hir::ExprKind::VirtUserRead},
                {"transmit","uart_write",hir::ExprKind::VirtUartWrite},
                {"process_id","pid_ecall",hir::ExprKind::VirtProcessId},
                {"user_write","console_ecall",hir::ExprKind::VirtUserWrite},
                {"ticks","read_mtime",hir::ExprKind::VirtTime},
                {"set_timer","write_mtimecmp",hir::ExprKind::VirtCompare},
                {"raise_ipi","write_msip",hir::ExprKind::VirtSignal},
                {"clear_ipi","clear_msip",hir::ExprKind::VirtClearIpi},
            };
            const std::span<const Bridge> bridges=file=="<std.atomic>"?
                std::span<const Bridge>(atomics):std::span<const Bridge>(devices);
            for (auto& def:unit.program.functions) for (const auto& bridge:bridges) {
                if (def.name!=bridge.name) continue;
                auto& call=def.body.at(0).expressions.at(0);
                if (call.kind!=hir::ExprKind::Call || call.name!=bridge.primitive)
                    throw Diagnostic("E_HIR","invalid standard library primitive",def.span);
                call.kind=bridge.kind;
                call.name.clear();
            }
        }
        if (contents && file=="<std.child>") {
            for (auto& def:unit.program.functions) if (def.name=="launch" || def.name=="pull" || def.name=="release") {
                auto& call=def.body.at(0).expressions.at(0);
                if (call.kind!=hir::ExprKind::Call || call.name!="child_exchange")
                    throw Diagnostic("E_HIR","invalid std.child primitive",def.span);
                call.kind=hir::ExprKind::Child;
                call.name.clear();
            }
        }
        if (contents && (file=="<std.net>" || file=="<std.system>")) {
            for (auto& def:unit.program.functions) if (def.name=="client_exchange" || def.name=="exchange" || def.name=="exchange_pair" || def.name=="exchange_blocks" || def.name=="exchange_range") {
                auto& call=def.body.at(0).expressions.at(0);
                if (call.kind!=hir::ExprKind::Call || call.name!="tcp_exchange")
                    throw Diagnostic("E_HIR","invalid std.net primitive",def.span);
                call.kind=def.name=="client_exchange"?hir::ExprKind::TcpClient:hir::ExprKind::Tcp;
                call.name.clear();
            }
        }
        if (contents && file=="<std.csv>") {
            using Derive=hir::Definition::DataDerivation;
            for (auto& def:unit.program.functions) {
                if (def.name=="typed_rows" || def.name=="deserialize" || def.name=="from_row")
                    def.derive_data=Derive::CsvRequest;
                if (def.name=="serialize" || def.name=="serialize_header" || def.name=="serialize_row" ||
                    def.name=="typed_writer" || def.name=="typed_writer_to")
                    def.derive_data=Derive::CsvWriteRequest;
                if (def.name=="column_names") def.derive_data=Derive::CsvNames;
                if (def.name=="encoded_fields") def.derive_data=Derive::CsvValues;
                if (def.name=="check_columns") def.derive_data=Derive::CsvHeader;
                if (def.name=="bind_row") def.derive_data=Derive::CsvRow;
                if (def.name=="from_cell") def.derive_data=Derive::CsvCell;
            }
        }
        if (contents && file=="<std.json>") {
            for (auto& def:unit.program.functions) {
                if (def.name=="quote" || def.name=="string_token") {
                    const bool quote=def.name=="quote";
                    auto& call=def.body.at(0).expressions.at(0);
                    if (call.kind!=hir::ExprKind::Call || call.name!=(quote?"json_quote_text":"json_read_string"))
                        throw Diagnostic("E_HIR","invalid std.json string primitive",def.span);
                    call.kind=quote?hir::ExprKind::JsonQuote:hir::ExprKind::JsonReadString;
                    call.name.clear();
                }
                if (def.name=="encode" || def.name=="encode_prefixed") def.derive_data=hir::Definition::DataDerivation::Encode;
                if (def.name=="to_document") def.derive_data=hir::Definition::DataDerivation::Document;
                if (def.name=="merged" || def.name=="patched") def.derive_data=hir::Definition::DataDerivation::UpdateRequest;
                if (def.name=="encode_bytes") def.derive_data=hir::Definition::DataDerivation::EncodeRequest;
                if (def.name=="deserialize" || def.name=="deserialize_detailed" ||
                    def.name=="deserialize_bytes" || def.name=="deserialize_bytes_detailed" ||
                    def.name=="read_array" || def.name=="read_array_bytes" || def.name=="read_array_stdin")
                    def.derive_data=hir::Definition::DataDerivation::DecodeRequest;
                if (def.name=="from_document") def.derive_data=hir::Definition::DataDerivation::Decode;
            }
        }
        normalize_imports(unit,file);
        return unit;
    };
    std::optional<std::string> root_contents;
    if (remote) root_contents=packages->git().source(owner->snapshot,physical.lexically_relative(owner->directory).generic_string());
    else if (library && previous) root_contents=previous->sources_.at(path);
    auto root=parse(path,std::move(root_contents));
    tests_=std::move(root.tests);
    // Only standalone test roots opt into the sibling layout. Never expand
    // package, library client, REPL or ordinary application search paths.
    std::vector<fs::path> test_roots;
    fs::path sibling;
    std::set<std::string,std::less<>> production;
    if (!packages && !library && !cell && !tests_.empty()) {
        for (auto base=directory; base!=base.root_path(); base=base.parent_path()) {
            if (base.filename()!="tests") continue;
            test_roots.push_back(directory);
            if (directory!=base) test_roots.push_back(base);
            auto src=base.parent_path()/"src";
            if (fs::is_directory(fs::symlink_status(src,ec))) {
                sibling=std::move(src);
                test_roots.push_back(sibling);
            }
            break;
        }
    }
    auto test_provider=[&](const frontend::SourceName& module,bool importing_root) {
        const auto leaf=module_file(module.text);
        fs::path provider;
        std::string tried;
        for (const auto& base:test_roots) {
            const auto candidate=base/leaf;
            if (!fs::is_regular_file(candidate,ec)) {
                if (!tried.empty()) tried+=" or ";
                tried+="'"+candidate.string()+"'";
                continue;
            }
            if (importing_root && candidate==physical) continue;
            if (importing_root || !provider.empty()) {
                const auto prior=importing_root?physical:provider/leaf;
                throw Diagnostic("E_IMPORT","ambiguous module '"+module.text+"' found in '"+prior.string()+
                                 "' and '"+candidate.string()+"'",module.span);
            }
            provider=base;
        }
        if (!importing_root && provider.empty())
            throw Diagnostic("E_IMPORT","cannot load module '"+module.text+"' from "+tried,module.span);
        return provider;
    };
    if (remote && root.program.script_span)
        throw Diagnostic("E_MODULE","published modules must contain declarations only",*root.program.script_span);
    if (!root.module && root.imports.empty() && root.exported.empty()) return std::move(root.program);
    root_module_=cell?path:(root.module?root.module->text:physical.stem().string());
    std::map<std::string,Unit,std::less<>> units;
    std::deque<std::string> pending{root_module_};
    // Load the library root when first imported but traverse its edges
    // after all client imports. Shared names then have a client snapshot
    // regardless of import order or depth.
    bool delayed_library=false,library_phase=false;
    if (library) {
        if (library->root_module_==root_module_ || library->local_files_.contains(root_module_))
            throw Diagnostic("E_MODULE","client root conflicts with library module '"+root_module_+"'",{path,0,0});
        client_modules_.insert(root_module_);
    }
    // On large local graphs, avoid a pair of filesystem queries for
    // every pair of modules. Hard links share a device and inode.
    std::map<std::pair<dev_t,ino_t>,std::string> identities;
    auto record_file=[&](const fs::path& file,const std::string& name,const Span& at,bool cached=false) {
        if (file.empty()) return;
        struct stat info{};
        if (::stat(file.c_str(),&info)!=0) {
            // A live REPL snapshot remains valid until explicit :reload,
            // even if the original file has been removed in the meantime.
            if (cached) return;
            throw Diagnostic("E_IO","cannot identify source '"+file.string()+"'",at);
        }
        auto [it,inserted]=identities.emplace(std::pair{info.st_dev,info.st_ino},name);
        if (!inserted)
            throw Diagnostic("E_MODULE","one source file cannot be loaded as both '"+it->second+"' and '"+name+"'",at);
    };
    // Git sources have virtual paths, never probe the host for them.
    std::map<fs::path,std::string> virtual_files;
    if (remote) virtual_files.emplace(physical,root_module_);
    else record_file(physical,root_module_,{path,0,0});
    units.emplace(root_module_,Unit{path,std::move(root),owner});
    while (!pending.empty() || delayed_library) {
        if (pending.empty()) {
            pending.push_back(library->root_module_);
            delayed_library=false;
            library_phase=true;
        }
        auto importer=std::move(pending.front());
        pending.pop_front();
        auto& current=units.at(importer);
        for (auto& import:current.source.imports) {
            if (import.module.text==root_module_ && !standard_source(root_module_).empty())
                throw Diagnostic("E_MODULE","application module conflicts with standard module '"+root_module_+"'",import.module.span);
            auto embedded=standard_source(import.module.text);
            auto& name=import.module.text;
            const bool supplied=library && embedded.empty() &&
                (name==library->root_module_ || library_phase);
            // Bind the edge before lookup. Different spellings of a single
            // module share an identity. Different versions never share one.
            const Package* provider=nullptr;
            std::string declared=name;
            if (packages && embedded.empty()) {
                if (!current.owner) throw Diagnostic("E_IMPORT","standard module imports a package source",import.module.span);
                auto resolution=packages->resolve(*current.owner,name,import.module.span);
                provider=&resolution.provider;
                declared=std::move(resolution.module);
                if (provider!=owner) {
                    auto identity=provider->id()+"/"+declared;
                    package_imports_.emplace(std::pair{importer,name},identity);
                    name=std::move(identity);
                }
            } else if (supplied && library_phase) {
                auto binding=library->package_imports_.find({importer,name});
                if (binding!=library->package_imports_.end()) {
                    name=binding->second;
                    declared=name.substr(name.find('/')+1);
                }
            }
            // Check even cached edges: a test helper imported earlier must
            // never satisfy a missing dependency of a production module.
            if (units.contains(name)) {
                if (test_roots.size()>1 && name==root_module_)
                    test_provider(import.module,true);
                if (!sibling.empty() && embedded.empty() && production.contains(importer) && !production.contains(name))
                    throw Diagnostic("E_IMPORT","source module '"+importer+"' cannot import test module '"+name+"'",import.module.span);
                continue;
            }
            // Use each library's already loaded graph. The second pass also
            // replays the client sources captured during the first pass.
            const auto* snapshot=supplied?library:previous;
            std::string snapshot_file;
            fs::path resolved;
            if (embedded.empty()) {
                // A new import must not implicitly reload a dependency whose
                // values are already live in the interactive session.
                if (library && !supplied) client_modules_.insert(name);
                if (supplied && name==library->root_module_) {
                    snapshot_file=library->root_file_;
                    resolved=fs::canonical(snapshot_file,ec);
                    if (ec) throw Diagnostic("E_IO","cannot resolve source '"+snapshot_file+"'",import.module.span);
                } else if (snapshot && snapshot->local_files_.contains(name)) {
                    snapshot_file=snapshot->local_files_.at(name);
                    resolved=snapshot_file;
                } else if (provider && !provider->snapshot.empty()) {
                    resolved=fs::path(provider->directory)/module_file(declared);
                } else if (provider) {
                    resolved=import_file(provider->directory,{declared,import.module.span});
                    packages->check_path(*provider,resolved,import.module.span);
                } else if (test_roots.size()>1) {
                    const auto base=test_provider(import.module,false);
                    if (base==sibling) production.insert(name);
                    else if (production.contains(importer))
                        throw Diagnostic("E_IMPORT","source module '"+importer+"' cannot import test module '"+name+"'",import.module.span);
                    resolved=import_file(base,import.module);
                } else resolved=import_file(directory,import.module);
                local_files_.emplace(import.module.text,resolved.string());
            }
            if (provider && !provider->snapshot.empty()) {
                auto [it,inserted]=virtual_files.emplace(resolved,name);
                if (!inserted)
                    throw Diagnostic("E_MODULE","one source file cannot be loaded as both '"+it->second+"' and '"+name+"'",import.module.span);
            } else record_file(resolved,name,import.module.span,!snapshot_file.empty());
            auto file=embedded.empty()?resolved.string():"<"+import.module.text+">";
            if (sources_.contains(file)) throw Diagnostic("E_MODULE","source name conflicts with standard module",import.module.span);
            std::optional<std::string> contents;
            if (!embedded.empty()) contents=embedded;
            else if (provider && !provider->snapshot.empty()) contents=packages->git().source(provider->snapshot,module_file(declared));
            else if (snapshot && !snapshot_file.empty()) contents=snapshot->sources_.at(snapshot_file);
            auto source=parse(file,std::move(contents),provider && provider!=owner?&name:nullptr);
            if (library && !supplied && library->local_files_.contains(name)) {
                const auto& other=library->local_files_.at(name);
                if (sources_.at(file)!=library->sources_.at(other))
                    throw Diagnostic("E_API_CONFLICT","ambiguous client and library sources for module '"+name+"'",
                        import.module.span,{{"client copy",{file,0,0}},{"library copy",{other,0,0}}});
            }
            if (source.module && source.module->text!=declared)
                throw Diagnostic("E_MODULE","module header must match the imported name '"+declared+"'",source.module->span,
                                 {{"imported here",import.module.span}});
            if (source.program.script_span)
                throw Diagnostic("E_MODULE","imported modules must contain declarations only",*source.program.script_span);
            for (auto& def:source.program.functions) def.imported_entry=def.entry_attribute.has_value();
            if (supplied && name==library->root_module_) delayed_library=true;
            else pending.push_back(name);
            units.emplace(import.module.text,Unit{std::move(file),std::move(source),provider});
        }
    }

    auto namespaces=std::make_shared<hir::SourceNamespaces>();
    for (auto& [logical,unit]:units) {
        auto& table=namespaces->modules[logical];
        auto& scope=namespaces->files[unit.file];
        scope.module=logical;
        std::map<std::string,Span,std::less<>> names;
        auto register_declarations=[&](auto& declarations) {
            for (auto& decl:declarations) {
                note_name(names,decl.name,decl.span);
                auto identity=hir::module_identity(logical,decl.name);
                table.emplace(decl.name,hir::ModuleSymbol{identity,unit.source.exported.contains(decl.name),decl.span});
                scope.direct.emplace(decl.name,identity);
                decl.name=std::move(identity);
            }
        };
        auto& program=unit.source.program;
        register_declarations(program.functions);
        register_declarations(program.structures);
        register_declarations(program.enums);
        register_declarations(program.interfaces);
        register_declarations(program.aliases);
        register_declarations(program.constants);
        // Only imports compete with root-script bindings. The ordinary HIR
        // remains responsible for lexical binding and shadowing otherwise.
        std::map<std::string,Span,std::less<>> script_names;
        root_bindings(program,script_names);
        for (const auto& import:unit.source.imports) {
            note_name(names,import.local.text,import.local.span);
            if (auto local=script_names.find(import.local.text);local!=script_names.end())
                note_name(names,local->first,local->second);
        }
    }

    hir::Program program=std::move(units.at(root_module_).source.program);
    for (auto& [logical,unit]:units) {
        auto& scope=namespaces->files.at(unit.file);
        for (const auto& import:unit.source.imports) {
            if (!import.member) {
                scope.qualifiers.emplace(import.local.text,import.module.text);
                continue;
            }
            const auto& symbols=namespaces->modules.at(import.module.text);
            auto symbol=symbols.find(import.member->text);
            if (symbol==symbols.end())
                throw Diagnostic("E_IMPORT","module '"+import.module.text+"' has no declaration '"+import.member->text+"'"+
                                 exported_hint(import.member->text,symbols),import.member->span);
            if (!symbol->second.exported)
                throw Diagnostic("E_VISIBILITY","'"+import.member->text+"' is not public in module '"+import.module.text+"'",import.member->span,
                                 {{"declared here",symbol->second.span}});
            scope.direct.emplace(import.local.text,symbol->second.identity);
        }
        if (logical==root_module_) continue;
        auto& declarations=unit.source.program;
        append(program.functions,declarations.functions);
        append(program.structures,declarations.structures);
        append(program.enums,declarations.enums);
        append(program.interfaces,declarations.interfaces);
        append(program.method_groups,declarations.method_groups);
        append(program.aliases,declarations.aliases);
        append(program.constants,declarations.constants);
        append(program.array_lengths,declarations.array_lengths);
    }
    program.namespaces=std::move(namespaces);
    return program;
}

std::string SourceProject::name_for_command(std::string_view name) const {
    if (root_module_.empty() || name==implicit_script_name) return std::string(name);
    if (name.find(':')!=name.npos) throw Diagnostic("E_FUNCTION","select a function declared in the root source file");
    return hir::module_identity(root_module_,name);
}
void SourceProject::protect_output(std::string_view output) const {
    std::error_code path_error;
    fs::path destination;
    if (!manifests_.empty()) {
        auto absolute=fs::absolute(output,path_error);
        if (!path_error) destination=fs::weakly_canonical(absolute,path_error);
    }
    for (const auto& manifest:manifests_) {
        std::error_code ec;
        if (manifest==output || (!path_error && destination==manifest) || fs::equivalent(manifest,fs::path(output),ec))
            throw Diagnostic("E_IO","output must differ from package manifest '"+manifest+"'");
    }
    for (const auto& [input,_]:sources_) {
        std::error_code ec;
        if (input==output || fs::equivalent(input,fs::path(output),ec))
            throw Diagnostic("E_IO","output must differ from source path '"+input+"'");
    }
}
std::string_view SourceProject::source(std::string_view file) const {
    auto found=sources_.find(file);
    return found==sources_.end()?std::string_view{}:std::string_view(found->second);
}
}
