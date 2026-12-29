#pragma once
#include "prove.hpp"
#include "session_key.hpp"
#include "symbol_display.hpp"
#include <set>

namespace lang {
// Only one successful request survives between commands. Every source
// is reloaded and verified before consulting this snapshot.
struct ProofSnapshot {
    using Roots=std::vector<std::string>;
    std::map<std::string,detail::QueryKey> functions;
    std::map<Roots,std::string> results;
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
    std::map<const Function*,Match> matches;
    static constexpr auto links=4*sizeof(void*);

    // Avoid packing an oversized dependency again for each obligation.
    Match compare(const Function& fn) {
        auto [it,first]=matches.try_emplace(&fn,Match::Oversized);
        if (!first) return it->second;
        auto key=detail::QueryKeyWriter::pack(budget-next.bytes,fn);
        // Never retain shared values, unbounded payloads or a partial key.
        if (key.bytes.empty()) return it->second;
        if (!key.backed.empty()) {
            it->second=Match::Shared;
            return it->second;
        }
        std::string name=fn.name;
        const auto size=sizeof(decltype(next.functions)::value_type)+links+
                        name.capacity()+1+key.bytes.capacity()+1;
        if (size>budget-next.bytes) return it->second;
        auto old=previous.functions.find(name);
        it->second=old==previous.functions.end()?Match::Missing:
                   old->second==key?Match::Same:Match::Changed;
        next.functions.emplace(std::move(name),std::move(key));
        next.bytes+=size;
        return it->second;
    }
public:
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
        auto check=[&]() -> std::string {
            ++checked;
            if (!plan) return prove_contracts(module,root);
            prove_header_calls(module,root,*plan);
            return {};
        };
        if (!budget) {
            auto result=check();
            explain("cache disabled");
            return result;
        }
        // Keep order and duplicates in the call plan. The descriptions
        // supply facts to the parent even without direct MIR call edges.
        ProofSnapshot::Roots roots{root.name};
        if (plan) {
            roots.push_back(plan->child->name);
            for (auto f:plan->descriptions) roots.push_back(f->name);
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
        auto include=[&](const std::string& name) {
            auto f=&module.function(name);
            if (seen.insert(f).second) queue.push_back(f);
        };
        for (const auto& name:roots) include(name);
        for (std::size_t i=0;i<queue.size();++i) {
            const auto& fn=*queue[i];
            auto match=compare(fn);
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
            for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
                // All static call, closure and function-reference targets.
                if (!inst.callee.empty()) include(inst.callee);
                for (const auto& task:inst.task_callees) include(task);
            }
        }
        if (same) ++reused;
        auto result=same?old->second:check();
        auto [it,added]=next.results.emplace(std::move(roots),result);
        bool not_saved=false;
        if (added) {
            auto size=sizeof(*it)+links+it->second.capacity()+1+it->first.capacity()*sizeof(std::string);
            for (const auto& name:it->first) size+=name.capacity()+1;
            if (size<=budget-next.bytes) next.bytes+=size;
            else {next.results.erase(it);not_saved=true;}
        }
        if (!same) explain(reason,dependency,not_saved);
        return result;
    }
};
}
