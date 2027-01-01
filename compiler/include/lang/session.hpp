#pragma once
#include "lang/hir.hpp"

#include <list>

namespace lang {

namespace detail {
class TypeArchive;
class InstructionArchive;
struct QueryKey {
    std::string bytes;
    std::vector<Value> backed;
    friend bool operator==(const QueryKey&,const QueryKey&)=default;
};
struct SignatureKey {
    std::string name;
    QueryKey key;
    bool missing,ignore_names;
};
}

enum class QueryReason { Missing, DefinitionChanged, DependencyChanged, NameResolutionChanged, Reused, Disabled };
struct QueryEvent {
    std::string function;
    QueryReason reason;
    // The first changed signature or source lookup when either invalidates this query.
    std::string dependency;
    bool retained{};
    // Lifted bodies restored as part of this query, never separate cache hits.
    std::vector<std::string> reused_lambdas{};
};
struct QueryReport {
    std::vector<QueryEvent> functions;
    std::size_t hits{};
    std::size_t misses{};
    std::size_t evicted{};
    std::size_t retained_entries{};
    std::size_t charged_bytes{};
};
// Exact primitive owners by method declaration site, including transparent aliases.
using PrimitiveReceivers=std::map<std::pair<std::string,std::uint64_t>,Type>;
struct Compilation {
    VerifiedModule module;
    QueryReport report;
    std::vector<hir::Local> cell_bindings{}; // snapshot order for a synthetic REPL cell
    std::vector<hir::CellAlias> cell_aliases{};
};
struct SessionLimits {
    hir::Limits semantic;
    std::size_t cache_bytes{8 * 1024 * 1024};
    std::size_t cache_entries{4096};
};

// Memory-only, per-session query cache. The byte budget charges owned
// payload and container capacities, not allocator metadata or process RSS.
// No persistent artifacts. A zero budget follows the same pipeline.
class CompilerSession {
public:
    explicit CompilerSession(SessionLimits limits = {}) : limits_(limits) {}
    CompilerSession(const CompilerSession&) = delete;
    CompilerSession& operator=(const CompilerSession&) = delete;
    Compilation compile(const std::vector<hir::Definition>& definitions);
    Compilation compile(const hir::Program& program,std::span<const hir::Parameter> retained={},
                        PrimitiveReceivers* receivers=nullptr,hir::ReplTypes* repl=nullptr);
    void clear_cache();
    // Applies immediately, evicting least recently used queries on shrink.
    void set_cache_budget(std::size_t bytes);
    std::size_t cache_bytes() const { return charged_; }
    std::size_t cache_entries() const { return entries_.size(); }
private:
    struct ArgumentBlock {
        const hir::TypeArguments types;
        std::size_t hash, charge, residents{};
        std::shared_ptr<const detail::TypeArchive> packed{};
    };
    using SharedArguments = std::vector<std::shared_ptr<ArgumentBlock>>;
    struct Entry {
        std::string name;
        detail::QueryKey source;
        std::uint64_t origin;
        bool implicit_script;
        std::vector<detail::SignatureKey> dependencies;
        hir::NameLookups name_lookups;
        hir::Specializations specializations;
        SharedArguments shared; // one accounting reference per distinct block
        std::vector<Function> functions; // source function and its lifted lambdas
        std::size_t charge;
        bool scoped;
        std::shared_ptr<const detail::TypeArchive> registers{};
        // Ordered like specializations. Zero denotes an ordinary request,
        // other values index shared blocks starting at one.
        std::vector<std::size_t> packed_arguments{};
        std::shared_ptr<const detail::InstructionArchive> instructions{};
    };
    using Entries = std::list<Entry>;
    SessionLimits limits_;
    Entries entries_; // most recently used first
    std::map<std::string, Entries::iterator> index_;
    std::size_t charged_{};
    Compilation compile_resolved(hir::PreparedProgram ready,bool replay_callbacks);
    void erase(Entries::iterator entry);
};

std::string_view query_reason(QueryReason reason);
} // namespace lang
