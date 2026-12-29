#pragma once
#include "prove.hpp"
#include "session_key.hpp"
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

class ProofRequest {
    const ProofSnapshot& previous;
    std::size_t budget;
    std::map<const Function*,std::optional<bool>> matches;
    static constexpr auto links=4*sizeof(void*);

    // A missing value means the key cannot fit. Record that once even
    // when the same oversized function occurs in many obligations.
    std::optional<bool> compare(const Function& fn) {
        auto [it,first]=matches.try_emplace(&fn);
        if (!first) return it->second;
        auto key=detail::QueryKeyWriter::pack(budget-next.bytes,fn);
        // Never retain shared values, unbounded payloads or a partial key.
        if (key.bytes.empty() || !key.backed.empty()) return std::nullopt;
        std::string name=fn.name;
        const auto size=sizeof(decltype(next.functions)::value_type)+links+
                        name.capacity()+1+key.bytes.capacity()+1;
        if (size>budget-next.bytes) return std::nullopt;
        auto old=previous.functions.find(name);
        bool same=old!=previous.functions.end() && old->second==key;
        next.functions.emplace(std::move(name),std::move(key));
        next.bytes+=size;
        it->second=same;
        return same;
    }
public:
    ProofSnapshot next;
    std::size_t reused{},checked{};
    ProofRequest(const ProofSnapshot& prior,std::size_t limit):previous(prior),budget(limit) {}

    std::string run(const VerifiedModule& module,const Function& root,const HeaderCalls* plan=nullptr) {
        auto check=[&]() -> std::string {
            ++checked;
            if (!plan) return prove_contracts(module,root);
            prove_header_calls(module,root,*plan);
            return {};
        };
        if (!budget) return check();
        // Keep order and duplicates in the call plan. The descriptions
        // supply facts to the parent even without direct MIR call edges.
        ProofSnapshot::Roots roots{root.name};
        if (plan) {
            roots.push_back(plan->child->name);
            for (auto f:plan->descriptions) roots.push_back(f->name);
        }
        auto old=previous.results.find(roots);
        bool same=old!=previous.results.end();
        std::set<const Function*> seen;
        std::vector<const Function*> queue;
        auto include=[&](const std::string& name) {
            auto f=&module.function(name);
            if (seen.insert(f).second) queue.push_back(f);
        };
        for (const auto& name:roots) include(name);
        for (std::size_t i=0;i<queue.size();++i) {
            const auto& fn=*queue[i];
            auto unchanged=compare(fn);
            if (!unchanged) return check();
            same&=*unchanged;
            for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
                // All static call, closure and function-reference targets.
                if (!inst.callee.empty()) include(inst.callee);
                for (const auto& task:inst.task_callees) include(task);
            }
        }
        if (same) ++reused;
        auto result=same?old->second:check();
        auto [it,added]=next.results.emplace(std::move(roots),result);
        if (added) {
            auto size=sizeof(*it)+links+it->second.capacity()+1+it->first.capacity()*sizeof(std::string);
            for (const auto& name:it->first) size+=name.capacity()+1;
            if (size<=budget-next.bytes) next.bytes+=size;
            else next.results.erase(it);
        }
        return result;
    }
};
}
