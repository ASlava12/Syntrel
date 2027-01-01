#include "callback_effects.hpp"
#include "return_inference.hpp"
#include "lang/session.hpp"
#include "mir_charge.hpp"
#include "mir_sites.hpp"
#include "session_key.hpp"
#include "session_types.hpp"
#include "session_instructions.hpp"

#include <algorithm>
#include <set>
#include <unordered_map>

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
            string(name); string(request.function); span(request.span);
            if (request.caller) string(*request.caller);
            capacity(request.flows);
            for (const auto& flow:request.flows) if (flow.initializer) span(*flow.initializer);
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

// The first pass may borrow inferred bounds from the last verified
// build. If evidence changed, restart only with the independent bounds.
// No speculative entry has been committed at this point.
struct StaleCallbacks { detail::CallbackBounds stable; };
template<class Build>
Compilation infer_session_callbacks(Build build) {
    return detail::infer_callbacks([&](auto& bounds) {
        if (bounds.empty()) {
            try { return build(bounds,true); }
            catch (StaleCallbacks& stale) { bounds=std::move(stale.stable); }
        }
        return build(bounds,false);
    });
}

struct CallbackReplay {
    detail::CallbackBounds stable,check;
};

// Propagate two facts over restored MIR, including lifted bodies and
// specializations. If a changed target depends on borrowed evidence,
// first prove every cached bit from operations in the current bodies.
// Otherwise a cycle could justify its own stale permissions.
CallbackReplay replay_bounds(const Module& module,const std::vector<bool>& reused,std::size_t effect_work) {
    CallbackReplay replay;
    for (std::size_t i=0;i<module.functions.size();++i) if (reused[i])
        for (const auto& ref:module.functions[i].reference_effects)
            if (ref.infer_callback && (ref.upper&effect_ambient))
                replay.stable[ref.function]|=ref.upper&effect_ambient;
    if (replay.stable.empty()) return replay;

    constexpr unsigned dirty=1,borrowed=2;
    struct Node { unsigned flags{}; std::vector<std::size_t> callers; };
    std::vector<Node> nodes(module.functions.size());
    std::vector<std::size_t> pending;
    auto mark=[&](std::size_t i,unsigned flags) {
        if (flags&~nodes[i].flags) {
            nodes[i].flags|=flags;
            pending.push_back(i);
        }
    };
    std::unordered_map<std::string_view,std::size_t> ids;
    for (std::size_t i=0;i<nodes.size();++i) ids.emplace(module.functions[i].name,i);
    for (std::size_t i=0;i<nodes.size();++i) {
        const auto& fn=module.functions[i];
        auto depend=[&](std::string_view target) {
            auto found=ids.find(target);
            if (found!=ids.end()) nodes[found->second].callers.push_back(i);
        };
        if (!reused[i]) mark(i,dirty);
        for (const auto& ref:fn.reference_effects) {
            if (reused[i] && ref.infer_callback && (ref.upper&effect_ambient)) mark(i,borrowed);
            depend(ref.function);
        }
        for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
            if (inst.op==Op::Call || inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate)
                depend(inst.callee);
            for (const auto& task:inst.task_callees) depend(task);
        }
    }
    while (!pending.empty()) {
        auto i=pending.back();
        pending.pop_back();
        for (auto caller:nodes[i].callers) mark(caller,nodes[i].flags);
    }
    bool stale=false;
    std::vector<EffectMask> grounded;
    for (auto it=replay.stable.begin();it!=replay.stable.end();) {
        auto found=ids.find(it->first);
        if (found!=ids.end() && !(nodes[found->second].flags&dirty)) {++it;continue;}
        if (found==ids.end()) stale=true;
        else {
            if (nodes[found->second].flags&borrowed) {
                if (grounded.empty()) grounded=detail::grounded_effects(module,effect_work);
                if (it->second&~grounded[found->second]) stale=true;
            }
            replay.check.insert(*it);
        }
        it=replay.stable.erase(it);
    }
    if (stale) throw StaleCallbacks{std::move(replay.stable)};
    return replay;
}

// Compare a declaration whose bytes moved uniformly, then translate only
// its own diagnostic sites. Inherited contract spans may lie outside it.
struct SourceShift {
    std::string_view file;
    std::uint64_t begin,end,destination;

    void operator()(hir::SpecializationRequest& request) const {
        (*this)(request.span);
        for (auto& flow:request.flows) if (flow.initializer) (*this)(*flow.initializer);
    }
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
    for (const auto& block:entry->shared)
        if (!--block->residents) charged_-=block->charge;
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
    return infer_session_callbacks([&](const auto& bounds,bool replay) {
        hir::PreparedProgram ready{definitions,hir::collect_signatures(definitions,limits_.semantic)};
        ready.callback_bounds=bounds;
        return compile_resolved(std::move(ready),replay);
    });
}
Compilation CompilerSession::compile(const hir::Program& program,std::span<const hir::Parameter> retained,
                                     PrimitiveReceivers* receivers,hir::ReplTypes* repl) {
    return infer_session_callbacks([&](const auto& bounds,bool replay) {
        auto ready=hir::prepare(program,limits_.semantic,retained,repl);
        ready.callback_bounds=bounds;
        if (!receivers) return compile_resolved(std::move(ready),replay);
        PrimitiveReceivers owners;
        auto record=[&](const hir::Definition& def) {
            if (def.receiver && hir::local_extension_target(def.parameters.front().type))
                owners.emplace(std::pair{def.span.file,def.span.begin},def.parameters.front().type);
        };
        for (const auto& def:ready.functions) record(def);
        for (const auto& [_,def]:ready.templates) record(def);
        auto compiled=compile_resolved(std::move(ready),replay);
        *receivers=std::move(owners);
        return compiled;
    });
}
Compilation CompilerSession::compile_resolved(hir::PreparedProgram ready,bool replay_callbacks) {
    const auto& definitions=ready.functions;
    const auto& signatures=ready.signatures;
    std::vector<bool> reused;
    auto changed_callback=[&](const auto& entry)->std::string {
        if (replay_callbacks) return {};
        for (const auto& fn:entry.functions) for (const auto& ref:fn.reference_effects) {
            if (!ref.infer_callback) continue;
            auto known=ready.callback_bounds.find(ref.function);
            auto mask=known==ready.callback_bounds.end()?0:known->second;
            if ((ref.upper&effect_ambient)!=mask) return ref.function;
        }
        return {};
    };
    QueryReport report;
    Module module;
    std::vector<hir::Local> cell_bindings;
    std::vector<hir::CellAlias> cell_aliases;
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
    detail::ArgumentEncodings encodings{limits_.cache_bytes};
    Entries pending;
    std::size_t pending_bytes=0;
    bool displaced_residents=false;
    // The lookup index lives for one compilation only. Eviction or a failed
    // verification must not leave the session holding unreferenced types.
    std::unordered_multimap<std::size_t,std::weak_ptr<ArgumentBlock>> pool;
    std::map<ArgumentBlock*,std::size_t> staged;
    using Storage=detail::ArgumentEncodings::Storage;
    std::map<Storage,std::weak_ptr<ArgumentBlock>,std::owner_less<Storage>> by_storage;
    // Restored arguments are shared for this compilation only. Weak owner
    // keys distinguish an evicted block from a later allocation at its address.
    using Owner=std::weak_ptr<ArgumentBlock>;
    std::map<Owner,hir::TypeArguments,std::owner_less<Owner>> expanded;
    auto arguments=[&](const std::shared_ptr<ArgumentBlock>& block)->const hir::TypeArguments& {
        if (!block->packed) return block->types;
        auto [it,inserted]=expanded.try_emplace(block);
        if (inserted) {
            std::vector<Type> types(block->packed->size());
            for (std::size_t i=0;i<types.size();++i) block->packed->restore(i,types[i]);
            it->second=std::move(types);
        }
        return it->second;
    };
    auto restore_arguments=[&](const Entry& entry,std::size_t index,hir::SpecializationRequest& request) {
        if (index<entry.packed_arguments.size())
            if (auto id=entry.packed_arguments[index]) request.arguments=arguments(entry.shared.at(id-1));
    };
    auto intern=[&](const hir::TypeArguments& args,std::size_t bytes) {
        // A warm compilation with no new requests needs no index.
        if (pool.empty()) {
            std::set<const ArgumentBlock*> indexed;
            for (const auto& entry:entries_)
                for (const auto& block:entry.shared)
                    if (indexed.insert(block.get()).second) pool.emplace(block->hash,block);
        }
        std::size_t hash=0;
        for (const auto& type:args) hash=hash*31+std::hash<std::string>{}(type.str());
        auto [first,last]=pool.equal_range(hash);
        for (auto it=first;it!=last;) {
            auto block=it->second.lock();
            if (!block) { it=pool.erase(it); continue; }
            if (arguments(block)==args) return block;
            ++it;
        }
        std::shared_ptr<const detail::TypeArchive> packed;
        if (bytes>sizeof(detail::TypeArchive)+sizeof(Type)) {
            detail::TypeArchive::Builder builder(std::min(bytes-1,limits_.cache_bytes));
            if (std::all_of(args.begin(),args.end(),[&](const Type& t){return builder.add(t);}))
                packed=builder.finish();
        }
        Charge cost;
        cost.add(sizeof(ArgumentBlock)+2*sizeof(void*));
        cost.add(packed?packed->bytes():bytes);
        auto block=std::make_shared<ArgumentBlock>(packed?hir::TypeArguments{}:args,hash,cost.total());
        if (packed) {
            block->packed=std::move(packed);
            expanded.emplace(block,args);
        }
        pool.emplace(hash,block);
        return block;
    };
    auto stage=[&](const hir::Definition& def,hir::LoweringInputs& item,std::span<Function> functions) {
        constexpr auto fixed=sizeof(Entry)+sizeof(std::pair<const std::string,Entries::iterator>)+8*sizeof(void*);
        Charge charge(limits_.cache_bytes);
        charge.add(fixed);
        std::string index_name=def.name;
        charge.string(index_name);
        charge.name_lookups(item.name_lookups);
        // ready.request already validated every demand. A cached instance
        // can only be reached after registering that same instance again,
        // so replaying its self-edge cannot discover another definition.
        // Keep all other specializations, including calls with changed T.
        if (ready.instantiated.contains(def.name)) item.specializations.erase(def.name);
        SharedArguments shared;
        Charge standalone(limits_.cache_bytes);
        std::map<ArgumentBlock*,std::size_t> distinct;
        std::vector<std::size_t> packed_arguments;
        std::size_t position=0;
        for (auto& [_,request]:item.specializations) {
            ++position;
            if (request.arguments.empty()) continue;
            auto storage=request.arguments.storage();
            std::shared_ptr<ArgumentBlock> block;
            if (auto prior=by_storage.find(storage);prior!=by_storage.end()) block=prior->second.lock();
            if (!block) {
                Charge payload;
                payload.add(sizeof(std::vector<Type>)+2*sizeof(void*));
                payload.capacity(request.arguments.values());
                for (const auto& arg:request.arguments) payload.type(arg);
                block=intern(request.arguments,payload.total());
                by_storage[storage]=block;
            }
            request.arguments=block->types;
            auto [it,inserted]=distinct.try_emplace(block.get(),shared.size()+1);
            if (block->packed) {
                packed_arguments.resize(position);
                packed_arguments.back()=it->second;
            }
            if (!inserted) continue;
            standalone.add(block->charge);
            if (standalone.over_budget()) return;
            shared.push_back(std::move(block));
        }
        charge.capacity(shared);
        charge.capacity(packed_arguments);
        charge.specializations(item.specializations);
        if (charge.over_budget() || functions.size()>(limits_.cache_bytes-charge.total())/sizeof(Function)) return;
        auto source=detail::QueryKeyWriter::pack(limits_.cache_bytes-charge.total(),def,&encodings);
        if (source.bytes.empty()) return;
        Entry entry{def.name,std::move(source),def.source_extent?def.source_extent->begin:0,def.implicit_script,
                    {},std::move(item.name_lookups),std::move(item.specializations),std::move(shared),{},0,scoped,{},std::move(packed_arguments)};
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
        entry.registers=detail::pack_register_types(functions,limits_.cache_bytes-charge.total());
        if (entry.registers) charge.add(entry.registers->bytes());
        if (charge.over_budget()) return;
        entry.instructions=detail::InstructionArchive::pack(functions,bool(entry.registers),
                                                            charge,limits_.cache_bytes-charge.total());
        if (charge.over_budget()) return;
        // The freshly lowered functions are private until verification.
        // Set aside archived columns so copying the remaining skeleton
        // never allocates a second array of full-size instructions.
        std::vector<std::vector<Instruction>> blocks;
        std::vector<Type> types;
        if (entry.instructions) {
            blocks.reserve(entry.instructions->blocks());
            for (auto& fn:functions) for (auto& block:fn.blocks)
                blocks.emplace_back().swap(block.instructions);
        }
        if (entry.registers) {
            types.reserve(entry.registers->size()-(entry.instructions?entry.instructions->size():0));
            detail::visit_register_types(functions,[&](Type& type){
                types.push_back(std::exchange(type,Type{}));
            });
        }
        entry.functions.assign(functions.begin(),functions.end());
        if (entry.registers) {
            std::size_t next=0;
            detail::visit_register_types(functions,[&](Type& type){type=std::move(types[next++]);});
        }
        if (entry.instructions) {
            std::size_t next=0;
            for (auto& fn:functions) for (auto& block:fn.blocks)
                blocks[next++].swap(block.instructions);
        }
        charge.capacity(entry.functions);
        for (const auto& fn:entry.functions) {
            if (charge.over_budget()) break;
            charge.function(fn);
        }
        if (charge.over_budget()) return;
        entry.charge=charge.total();
        if (entry.charge>limits_.cache_bytes-standalone.total()) return;
        // Reserve the incoming references before dropping earlier users.
        auto extra=entry.charge;
        for (const auto& block:entry.shared)
            if (!staged[block.get()]++) extra+=block->charge;
        while (!pending.empty() && (pending.size()>=limits_.cache_entries ||
                                     extra>limits_.cache_bytes-pending_bytes)) {
            pending_bytes-=pending.front().charge;
            for (const auto& block:pending.front().shared) {
                auto it=staged.find(block.get());
                if (!--it->second) {
                    pending_bytes-=block->charge;
                    staged.erase(it);
                }
            }
            pending.pop_front();
            displaced_residents=true;
            ++report.evicted;
        }
        pending_bytes+=extra;
        pending.push_back(std::move(entry));
    };
    struct Restore {
        std::size_t offset,count;
        std::shared_ptr<const detail::TypeArchive> types;
    };
    std::vector<Restore> deferred_types;
    Type cached_result;
    hir::ResultInference inference(ready,limits_.semantic,[&](const hir::Definition& def)->const Type* {
        auto found=index_.find(def.name);
        if (!enabled || def.cell_mutability || found==index_.end()) return nullptr;
        const auto& old=*found->second;
        if (old.scoped!=scoped || !changed_callback(old).empty() || !detail::QueryKeyWriter::matches(old.source,def,&encodings) ||
            !changed_lookup(old.name_lookups,ready.namespaces.get()).empty()) return nullptr;
        auto dependency=changed_dependency(old.dependencies,signatures);
        auto shift_request=[&](hir::SpecializationRequest& request) {
            if (!def.source_extent || def.source_extent->begin==old.origin) return;
            const auto& to=*def.source_extent;
            SourceShift shift{to.file,old.origin,old.origin+(to.end-to.begin),to.begin};
            shift(request);
        };
        if (dependency.empty()) {
            const auto& fn=old.functions.front();
            if (!old.registers) return &fn.declared_result();
            old.registers->restore(0,cached_result);
            return std::ranges::any_of(fn.inout_parameters,[](bool b){return b;})
                ? &cached_result.elements.at(0) : &cached_result;
        }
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
                    if (!old.packed_arguments.empty())
                        restore_arguments(old,std::distance(old.specializations.begin(),prior),*need.instance);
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
            const bool unchanged=detail::QueryKeyWriter::matches(old->source,def,&encodings);
            if (!unchanged) event.reason=QueryReason::DefinitionChanged;
            else if (old->scoped!=scoped) event.reason=QueryReason::NameResolutionChanged;
            else if (event.dependency=changed_lookup(old->name_lookups,ready.namespaces.get());!event.dependency.empty())
                event.reason=QueryReason::NameResolutionChanged;
            else {
                event.dependency=changed_callback(*old);
                if (event.dependency.empty()) event.dependency=changed_dependency(old->dependencies,signatures);
                if (event.dependency.empty()) {
                    auto offset=module.functions.size();
                    module.functions.insert(module.functions.end(),old->functions.begin(),old->functions.end());
                    if (replay_callbacks) reused.resize(module.functions.size(),true);
                    if (old->instructions) old->instructions->restore(std::span<Function>(module.functions).subspan(offset));
                    if (old->registers)
                        deferred_types.push_back({offset,old->functions.size(),old->registers});
                    entries_.splice(entries_.begin(),entries_,old);
                    event.reason=QueryReason::Reused;
                    for (std::size_t j=1;j<old->functions.size();++j)
                        event.reused_lambdas.push_back(old->functions[j].name);
                    event.retained=true;
                    ++report.hits;
                    report.functions.push_back(std::move(event));
                    std::optional<SourceShift> shift;
                    if (def.source_extent && def.source_extent->begin!=old->origin) {
                        const auto& to=*def.source_extent;
                        shift=SourceShift{to.file,old->origin,old->origin+(to.end-to.begin),to.begin};
                        for (auto& fn:std::span<Function>(module.functions).subspan(offset)) detail::visit_sites(fn,*shift);
                    }
                    auto requests=old->specializations;
                    if (shift || !old->packed_arguments.empty()) {
                        std::size_t position=0;
                        for (auto& [_,request]:requests) {
                            restore_arguments(*old,position++,request);
                            if (shift) (*shift)(request);
                        }
                    }
                    ready.request(std::move(requests),limits_.semantic);
                    ready.functions[i]=hir::Definition{};
                    continue;
                }
                event.reason=QueryReason::DependencyChanged;
            }
            erase(old);
        }
        auto offset=module.functions.size();
        auto resolved=inference.lower(i,module.functions,&cell_bindings,&cell_aliases);
        if (replay_callbacks) reused.resize(module.functions.size(),false);
        auto count=module.functions.size()-offset;
        ready.request(resolved.specializations,limits_.semantic);
        ++report.misses;
        if (cache_definition) stage(definitions[i],resolved,std::span<Function>(module.functions).subspan(offset,count));
        ready.functions[i]=hir::Definition{};
        report.functions.push_back(std::move(event));
    }
    module.effect_requirements=ready.take_effect_requirements();
    // Cache replay needs names and sites during discovery, but register
    // trees are only read by MIR verification. Release the worklist first.
    // Pruning itself is still conditional on successful verification.
    std::vector<Entries::iterator> obsolete;
    for (auto current=entries_.begin();current!=entries_.end();++current) {
        if (current->implicit_script && script_present) continue;
        auto found=signatures.find(current->name);
        if (found==signatures.end() || found->second.constructor || !found->second.type_parameters.empty())
            obsolete.push_back(current);
    }
    ready=hir::PreparedProgram{};
    expanded.clear();
    encodings.entries.clear();
    for (const auto& restore:deferred_types) {
        std::size_t slot=0;
        detail::visit_register_types(std::span<Function>(module.functions).subspan(restore.offset,restore.count),
            [&](Type& type){restore.types->restore(slot++,type);});
    }
    CallbackReplay replay;
    if (replay_callbacks && report.hits && report.misses)
        replay=replay_bounds(module,reused,limits_.semantic.mir.effect_work);
    auto verified=[&] {
        try {
            return VerifiedModule::verify(std::move(module),limits_.semantic.mir);
        } catch (detail::RefineCallbacks& next) {
            // A new reference may have inherited a permission that an
            // edited leaf has lost. Do not retain provisional refinements.
            if (!replay.check.empty()) throw StaleCallbacks{std::move(replay.stable)};
            next.bounds.merge(replay.stable);
            throw;
        } catch (const Diagnostic&) {
            if (!replay.check.empty()) throw StaleCallbacks{std::move(replay.stable)};
            throw;
        }
    }();
    if (!replay.check.empty()) {
        for (const auto& fn:verified.get().functions) {
            auto it=replay.check.find(fn.name);
            if (it!=replay.check.end() && (fn.published_effects()&effect_ambient)!=it->second)
                throw StaleCallbacks{std::move(replay.stable)};
        }
    }
    for (auto current:obsolete) {
        erase(current);
        ++report.evicted;
    }
    // Only verified entries participate in resident accounting. Reserve
    // shared references first so evicting their previous owners is free.
    for (auto [block,count]:staged) {
        if (block->residents) pending_bytes-=block->charge;
        block->residents+=count;
    }
    // A staged eviction means the new entries alone filled the LRU.
    // In insertion order every older resident would have left first.
    while (!entries_.empty() && (displaced_residents ||
            entries_.size()>limits_.cache_entries-pending.size() ||
            charged_>limits_.cache_bytes-pending_bytes)) {
        erase(std::prev(entries_.end()));
        ++report.evicted;
    }
    charged_+=pending_bytes;
    while (!pending.empty()) {
        auto item=pending.begin();
        index_.emplace(item->name,item);
        entries_.splice(entries_.begin(),pending,item);
    }
    // An entry used earlier in the same compile may have been evicted.
    for (auto& event : report.functions) event.retained=index_.contains(event.function);
    report.retained_entries=entries_.size();
    report.charged_bytes=charged_;
    return {std::move(verified),std::move(report),std::move(cell_bindings),std::move(cell_aliases)};
}
} // namespace lang
