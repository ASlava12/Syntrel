#include "return_inference.hpp"
#include "lang/session.hpp"
#include "mir_charge.hpp"
#include "mir_sites.hpp"
#include "session_key.hpp"

#include <algorithm>

namespace lang {
namespace {
class Charge : public detail::MIRCharge {
public:
    using detail::MIRCharge::MIRCharge;
    void key(const detail::QueryKey& key) {
        string(key.bytes);
        capacity(key.backed);
        for (const auto& item:key.backed) value(item);
    }
    void name_lookups(const hir::NameLookups& lookups) {
        for (const auto& [key,identity]:lookups) {
            add(sizeof(hir::NameLookups::value_type)+4*sizeof(void*));
            string(key.first);string(key.second);string(identity);
        }
    }
    void specializations(const hir::Specializations& requests) {
        for (const auto& [name,request]:requests) {
            add(sizeof(hir::Specializations::value_type)+4*sizeof(void*));
            string(name); string(request.function); span(request.span); capacity(request.arguments);
            for (const auto& arg:request.arguments) type(arg);
        }
    }
};
std::string changed_dependency(const std::vector<detail::SignatureKey>& dependencies,const hir::Signatures& current,
                               std::string_view skip={}) {
    for (const auto& old:dependencies) {
        if (!skip.empty() && old.name==skip) continue;
        auto found=current.find(old.name);
        if (old.missing) { if (found!=current.end()) return old.name; continue; }
        if (found==current.end() ||
            !detail::QueryKeyWriter::matches(old.key,found->second,old.ignore_names))
            return old.name;
    }
    return {};
}
std::string changed_lookup(const hir::NameLookups& lookups,const hir::SourceNamespaces* current) {
    for (const auto& [key,identity]:lookups) {
        try {
            if ((current?current->lookup(key.second,{key.first,0,0}):key.second)==identity) continue;
        } catch (const Diagnostic& d) {
            if (d.code!="E_IMPORT" && d.code!="E_VISIBILITY") throw;
            // Re-resolve the definition to report any error at the actual use.
        }
        return key.second;
    }
    return {};
}

// Compare a declaration whose bytes moved uniformly, then translate only
// its own diagnostic sites. Inherited contract spans may lie outside it.
struct SourceShift {
    std::string_view file;
    std::uint64_t begin,end,destination;

    void operator()(Span& site) const {
        if (site.file!=file || site.begin<begin || site.end>end || site.end<site.begin) return;
        site.begin=destination+(site.begin-begin);
        site.end=destination+(site.end-begin);
    }
};
} // namespace

std::string_view query_reason(QueryReason reason) {
    switch (reason) {
    case QueryReason::Missing: return "not cached";
    case QueryReason::DefinitionChanged: return "definition changed";
    case QueryReason::DependencyChanged: return "consulted signature changed";
    case QueryReason::NameResolutionChanged: return "name resolution changed";
    case QueryReason::Reused: return "reused";
    case QueryReason::Disabled: return "cache disabled";
    }
    return "unknown";
}

void CompilerSession::erase(Entries::iterator entry) {
    index_.erase(entry->name);
    charged_ -= entry->charge;
    entries_.erase(entry);
}
void CompilerSession::set_cache_budget(std::size_t bytes) {
    limits_.cache_bytes=bytes;
    while (charged_>bytes) erase(std::prev(entries_.end()));
}
void CompilerSession::clear_cache() {
    index_.clear();
    entries_.clear();
    charged_=0;
}

Compilation CompilerSession::compile(const std::vector<hir::Definition>& definitions) {
    if (std::any_of(definitions.begin(),definitions.end(),[](const auto& d){return !d.generic_parameters.empty() || !d.parameter_defaults.empty();})) {
        hir::Program program; program.functions=definitions;
        return compile(program);
    }
    auto signatures=hir::collect_signatures(definitions,limits_.semantic);
    return compile_resolved({definitions,std::move(signatures)});
}
Compilation CompilerSession::compile(const hir::Program& program,std::span<const hir::Parameter> retained) {
    return compile_resolved(hir::prepare(program,limits_.semantic,retained));
}
Compilation CompilerSession::compile_resolved(hir::PreparedProgram ready) {
    const auto& definitions=ready.functions;
    const auto& signatures=ready.signatures;
    QueryReport report;
    Module module;
    std::vector<hir::Local> cell_bindings;
    module.functions.reserve(definitions.size());
    report.functions.reserve(definitions.size());
    const bool enabled=limits_.cache_bytes && limits_.cache_entries;
    const bool scoped=static_cast<bool>(ready.namespaces);
    // Cache hits replay specialization demands, discovering exactly the
    // same worklist as a cold compile. Dead instances are pruned only after
    // that worklist has been exhausted and verified.
    const bool script_present=std::any_of(definitions.begin(),definitions.end(),[](const auto& def){return def.implicit_script;});
    // Stage lowered queries under the same limits as the resident LRU.
    // They are not visible to lookups until the whole module verifies.
    Entries pending;
    std::size_t pending_bytes=0;
    bool displaced_residents=false;
    auto stage=[&](const hir::Definition& def,hir::LoweringInputs& item,std::span<const Function> functions) {
        constexpr auto fixed=sizeof(Entry)+sizeof(std::pair<const std::string,Entries::iterator>)+8*sizeof(void*);
        Charge charge(limits_.cache_bytes);
        charge.add(fixed);
        std::string index_name=def.name;
        charge.string(index_name);
        charge.name_lookups(item.name_lookups);
        charge.specializations(item.specializations);
        if (charge.over_budget() || functions.size()>(limits_.cache_bytes-charge.total())/sizeof(Function)) return;
        auto source=detail::QueryKeyWriter::pack(limits_.cache_bytes-charge.total(),def);
        if (source.bytes.empty()) return;
        Entry entry{def.name,std::move(source),def.source_extent?def.source_extent->begin:0,def.implicit_script,
                    {},std::move(item.name_lookups),std::move(item.specializations),{},0,scoped};
        charge.string(entry.name);
        charge.key(entry.source);
        if (charge.over_budget() || item.dependencies.size()>(limits_.cache_bytes-charge.total())/sizeof(detail::SignatureKey)) return;
        entry.dependencies.reserve(item.dependencies.size());
        charge.capacity(entry.dependencies);
        for (const auto& [name,sig]:item.dependencies) {
            if (charge.over_budget()) break;
            const bool ignore_names=!sig.constructor && sig.names.empty();
            auto key=detail::QueryKeyWriter::pack(limits_.cache_bytes-charge.total(),sig,ignore_names);
            if (key.bytes.empty()) break;
            auto& dep=entry.dependencies.emplace_back(detail::SignatureKey{name,std::move(key),sig.missing,ignore_names});
            charge.string(dep.name);
            charge.key(dep.key);
        }
        if (charge.over_budget() || entry.dependencies.size()!=item.dependencies.size()) return;
        // Charge the retained copies. Spare capacity in the live module is
        // not part of this cache and must not reject an exact fit.
        entry.functions.reserve(functions.size());
        charge.capacity(entry.functions);
        for (const auto& fn:functions) {
            if (charge.over_budget()) break;
            charge.function(entry.functions.emplace_back(fn));
        }
        if (charge.over_budget()) return;
        entry.charge=charge.total();
        while (!pending.empty() && (pending.size()>=limits_.cache_entries ||
                                     entry.charge>limits_.cache_bytes-pending_bytes)) {
            pending_bytes-=pending.front().charge;
            pending.pop_front();
            displaced_residents=true;
            ++report.evicted;
        }
        pending_bytes+=entry.charge;
        pending.push_back(std::move(entry));
    };
    hir::ResultInference inference(ready,limits_.semantic,[&](const hir::Definition& def)->const Type* {
        auto found=index_.find(def.name);
        if (!enabled || def.cell_mutability || found==index_.end()) return nullptr;
        const auto& old=*found->second;
        if (old.scoped!=scoped || !detail::QueryKeyWriter::matches(old.source,def) ||
            !changed_lookup(old.name_lookups,ready.namespaces.get()).empty()) return nullptr;
        auto dependency=changed_dependency(old.dependencies,signatures);
        auto shift_request=[&](hir::SpecializationRequest& request) {
            if (!def.source_extent || def.source_extent->begin==old.origin) return;
            const auto& to=*def.source_extent;
            SourceShift shift{to.file,old.origin,old.origin+(to.end-to.begin),to.begin};
            shift(request.span);
        };
        if (dependency.empty()) return &old.functions.front().declared_result();
        auto current=signatures.find(dependency);
        if (current!=signatures.end() && current->second.type_parameters.empty() && hir::pending_result(current->second.result))
            throw hir::NeedResult{dependency};
        // A specialization has no signature until requested in this build.
        // Replay only after validating the template and all other dependencies.
        if (current==signatures.end()) {
            auto prior=old.specializations.find(dependency);
            if (prior!=old.specializations.end() && changed_dependency(old.dependencies,signatures,dependency).empty()) {
                auto source=signatures.find(prior->second.function);
                if (source!=signatures.end() && hir::pending_result(source->second.result)) {
                    hir::NeedResult need{dependency};
                    need.instance=prior->second;
                    shift_request(*need.instance);
                    throw need;
                }
            }
        }
        return nullptr;
    });
    for (std::size_t i=0; i<definitions.size(); ++i) {
        inference.prepare(i);
        const auto& def=definitions[i];
        const bool cache_definition=enabled && !def.cell_mutability;
        QueryEvent event{def.name,cache_definition?QueryReason::Missing:QueryReason::Disabled,{},false};
        auto cached=index_.find(def.name);
        if (cache_definition && cached!=index_.end()) {
            auto old=cached->second;
            const bool unchanged=detail::QueryKeyWriter::matches(old->source,def);
            if (!unchanged) event.reason=QueryReason::DefinitionChanged;
            else if (old->scoped!=scoped) event.reason=QueryReason::NameResolutionChanged;
            else if (event.dependency=changed_lookup(old->name_lookups,ready.namespaces.get());!event.dependency.empty())
                event.reason=QueryReason::NameResolutionChanged;
            else {
                event.dependency=changed_dependency(old->dependencies,signatures);
                if (event.dependency.empty()) {
                    auto offset=module.functions.size();
                    module.functions.insert(module.functions.end(),old->functions.begin(),old->functions.end());
                    entries_.splice(entries_.begin(),entries_,old);
                    event.reason=QueryReason::Reused;
                    event.retained=true;
                    ++report.hits;
                    report.functions.push_back(std::move(event));
                    if (def.source_extent && def.source_extent->begin!=old->origin) {
                        const auto& to=*def.source_extent;
                        SourceShift shift{to.file,old->origin,old->origin+(to.end-to.begin),to.begin};
                        for (auto& fn:std::span<Function>(module.functions).subspan(offset)) detail::visit_sites(fn,shift);
                        auto requests=old->specializations;
                        for (auto& [_,request]:requests) shift(request.span);
                        ready.request(requests,limits_.semantic);
                    } else ready.request(old->specializations,limits_.semantic);
                    ready.functions[i]=hir::Definition{};
                    continue;
                }
                event.reason=QueryReason::DependencyChanged;
            }
            erase(old);
        }
        auto offset=module.functions.size();
        auto resolved=inference.lower(i,module.functions,&cell_bindings);
        auto count=module.functions.size()-offset;
        ready.request(resolved.specializations,limits_.semantic);
        ++report.misses;
        if (cache_definition) stage(definitions[i],resolved,std::span<const Function>(module.functions).subspan(offset,count));
        ready.functions[i]=hir::Definition{};
        report.functions.push_back(std::move(event));
    }
    module.effect_requirements=ready.take_effect_requirements();
    auto verified=VerifiedModule::verify(std::move(module),limits_.semantic.mir);
    for (auto it=entries_.begin();it!=entries_.end();) {
        auto current=it++;
        if (current->implicit_script && script_present) continue;
        auto found=signatures.find(current->name);
        if (found==signatures.end() || found->second.constructor || !found->second.type_parameters.empty()) {
            erase(current);
            ++report.evicted;
        }
    }
    // A staged eviction means the new entries alone filled the LRU.
    // In insertion order every older resident would have left first.
    while (!entries_.empty() && (displaced_residents ||
            entries_.size()>limits_.cache_entries-pending.size() ||
            charged_>limits_.cache_bytes-pending_bytes)) {
        erase(std::prev(entries_.end()));
        ++report.evicted;
    }
    while (!pending.empty()) {
        auto item=pending.begin();
        index_.emplace(item->name,item);
        charged_+=item->charge;
        entries_.splice(entries_.begin(),pending,item);
    }
    // An entry used earlier in the same compile may have been evicted.
    for (auto& event : report.functions) event.retained=index_.contains(event.function);
    report.retained_entries=entries_.size();
    report.charged_bytes=charged_;
    return {std::move(verified),std::move(report),std::move(cell_bindings)};
}
} // namespace lang
