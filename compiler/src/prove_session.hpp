#pragma once
#include "prove.hpp"
#include "check_cache.hpp"
#include "session_key.hpp"
#include "symbol_display.hpp"
#include <set>

namespace lang {
// Only one successful request survives between commands. Every source
// is reloaded and verified before consulting this snapshot.
struct ProofSnapshot {
    using Roots=std::vector<std::string>;
    std::map<std::string,detail::QueryKey> functions;
    // One character per byte operation, in closure traversal order.
    // Only a completed symbolic proof may leave a direction unconstrained.
    struct Result {std::string message,orders;};
    std::map<Roots,Result> results;
    std::size_t bytes{};
};

// Keep only a bounded explanation of the last successful request.
// No pointers into the project or the proof snapshot survive the request.
struct ProofChanges {
    std::string lines;
    std::size_t omitted{};
    void add(std::size_t index,std::string_view path,std::string_view label,
             std::string_view reason,const Function* dependency,bool not_saved) {
        constexpr std::size_t limit=64*1024;
        if (omitted || path.size()>limit || label.size()>limit ||
            (dependency && dependency->name.size()>limit)) {
            ++omitted;
            return;
        }
        std::string line="  "+std::to_string(index)+". ";
        if (!path.empty()) {line+=path;line+=" ";}
        line+=display_symbol(label);
        line+=" — ";
        line+=reason;
        if (dependency) {
            line+=" ";
            if (dependency->name.starts_with("<prove:")) line+="(generated call description)";
            else line+=display_symbol(dependency->name);
        }
        if (not_saved) line+=" (result exceeds remaining cache budget)";
        line+='\n';
        if (line.size()>limit-lines.size()) ++omitted;
        else lines+=line;
    }
};

class ProofRequest {
    const ProofSnapshot& previous;
    std::size_t budget;
    ProofChanges* changes;
    std::string_view initial;
    enum class Match { Same, Changed, Missing, Oversized, Shared };
    struct Comparison {
        Match match=Match::Oversized;
        std::vector<const Instruction*> sites;
    };
    std::map<const Function*,Comparison> matches;
    static char direction(const Instruction* inst) {
        return inst->op==Op::ReadBE || inst->op==Op::WriteBE?'B':'L';
    }
    static constexpr auto links=4*sizeof(void*);

    // Avoid packing an oversized dependency again for each obligation.
    const Comparison& compare(const Function& fn) {
        auto [it,first]=matches.try_emplace(&fn);
        if (!first) return it->second;
        auto key=detail::QueryKeyWriter::pack(budget-next.bytes,fn,&it->second.sites);
        // Never retain shared values, unbounded payloads or a partial key.
        if (key.bytes.empty()) return it->second;
        if (!key.backed.empty()) {
            it->second.match=Match::Shared;
            return it->second;
        }
        std::string name=fn.name;
        const auto size=sizeof(decltype(next.functions)::value_type)+links+
                        name.capacity()+1+key.bytes.capacity()+1;
        if (size>budget-next.bytes) return it->second;
        auto old=previous.functions.find(name);
        it->second.match=old==previous.functions.end()?Match::Missing:
                   old->second==key?Match::Same:Match::Changed;
        next.functions.emplace(std::move(name),std::move(key));
        next.bytes+=size;
        return it->second;
    }
public:
    CheckCache* disk{};
    ProofSnapshot next;
    std::size_t reused{},checked{};
    ProofRequest(const ProofSnapshot& prior,std::size_t limit,ProofChanges* report=nullptr,
                 std::string_view start={})
        :previous(prior),budget(limit),changes(report),initial(start) {}

    std::string run(const VerifiedModule& module,const Function& root,const HeaderCalls* plan=nullptr,
                    std::string_view path={},std::string_view label={}) {
        auto explain=[&](std::string_view reason,const Function* dependency=nullptr,bool not_saved=false) {
            if (changes) changes->add(checked+reused,path,label.empty()?root.name:label,
                                      reason,dependency,not_saved);
        };
        auto check=[&](ProofAccess* trace=nullptr) -> std::string {
            ++checked;
            if (!plan) return prove_contracts(module,root,trace);
            prove_header_calls(module,root,*plan,trace);
            return {};
        };
        // Keep order and duplicates in the call plan. The descriptions
        // supply facts to the parent even without direct MIR call edges.
        ProofSnapshot::Roots roots{root.name};
        if (plan) {
            roots.push_back(plan->child->name);
            for (auto f:plan->descriptions) roots.push_back(f->name);
        }
        if (disk) {
            auto key=disk->key(module,roots,true);
            if (disk->hit(key)) {
                ++reused;
                disk->passed(key);
                return "REUSED: proof";
            }
            auto result=check();
            disk->passed(key);
            return result;
        }
        if (!budget) {
            auto result=check();
            explain("cache disabled");
            return result;
        }
        auto old=previous.results.find(roots);
        bool same=old!=previous.results.end();
        std::string_view reason;
        const Function* dependency=nullptr;
        if (!same && changes) {
            // Same root with a different ordered list of descriptions.
            auto prior=previous.results.lower_bound({root.name});
            if (prior!=previous.results.end() && prior->first.front()==root.name) reason="call plan changed";
            else reason=initial.empty()?"no saved result":initial;
        }
        std::set<const Function*> seen;
        std::vector<const Function*> queue;
        std::vector<const Instruction*> sites;
        auto include=[&](const std::string& name) {
            auto f=&module.function(name);
            if (seen.insert(f).second) queue.push_back(f);
        };
        for (const auto& name:roots) include(name);
        for (std::size_t i=0;i<queue.size();++i) {
            const auto& fn=*queue[i];
            const auto& [match,local]=compare(fn);
            if (match==Match::Oversized || match==Match::Shared) {
                auto result=check();
                explain(match==Match::Oversized?"insufficient cache budget":"uncacheable shared literal",
                        &fn==&root?nullptr:&fn);
                return result;
            }
            if (same && match!=Match::Same) {
                same=false;
                if (&fn==&root) reason="root changed";
                else {
                    reason=match==Match::Missing?"no saved dependency":"dependency changed";
                    dependency=&fn;
                }
            }
            // Equal shape keys fix the traversal order, call edges and
            // operation positions. A hit also requires every observed
            // direction to agree, including those in child descriptions.
            for (auto site:local) {
                if (same && sites.size()<old->second.orders.size()) {
                    auto prior=old->second.orders[sites.size()];
                    if (prior!='-' && prior!=direction(site)) {
                        same=false;
                        reason="byte order changed";
                        if (&fn!=&root) dependency=&fn;
                    }
                }
                sites.push_back(site);
            }
            for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
                // All static call, closure and function-reference targets.
                if (!inst.callee.empty()) include(inst.callee);
                for (const auto& task:inst.task_callees) include(task);
            }
        }
        if (same && sites.size()!=old->second.orders.size()) {
            same=false;
            reason="byte operation count changed";
        }
        ProofSnapshot::Result saved;
        if (same) {
            ++reused;
            saved=old->second;
        } else {
            ProofAccess trace;
            saved.message=check(sites.empty()?nullptr:&trace);
            for (auto site:sites) {
                const bool used=trace.byte_order.erase(site)!=0;
                saved.orders+=(!trace.symbolic || used)?direction(site):'-';
            }
            // No proof with an observation outside the key can be cached.
            if (!trace.byte_order.empty()) {
                explain("unmapped byte operation");
                return saved.message;
            }
        }
        auto result=saved.message;
        auto [it,added]=next.results.emplace(std::move(roots),std::move(saved));
        bool not_saved=false;
        if (added) {
            auto size=sizeof(*it)+links+it->second.message.capacity()+1+
                      it->second.orders.capacity()+1+it->first.capacity()*sizeof(std::string);
            for (const auto& name:it->first) size+=name.capacity()+1;
            if (size<=budget-next.bytes) next.bytes+=size;
            else {next.results.erase(it);not_saved=true;}
        }
        if (!same) explain(reason,dependency,not_saved);
        return result;
    }
};
}
